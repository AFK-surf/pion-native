#!/usr/bin/env python3
"""Every order in which `pion_aio_tasks.h` can copy what a task left on its stack while threads go on with it.

What is to hold: when `look_judge` accepts a copy, all that it says lay there like that at one moment of it.
It retries or leaves out a copy across a switch, even when two copies look alike.

There is one task that is looked at, `F`, and others that are only there to be switched to. What `F` leaves behind is `at`, where it
stopped, and two words of its stack. Here each says for which of its rests it was written, or that it is being written: so a copy that
is made of two rests is seen. One step is one access to memory that is shared. The system copies the pieces of a look in their order,
but what lies in one piece in any. What a thread writes with no jump to another stack in between, nor a fence, the compiler may have it
write in any order, each time another one. x86-64 shows what a thread writes in the order in which it did, so one order of all steps is
right there. (On arm64 two copies have to be alike each time, and all threads halt in between: a word that is the same in both was the
same at that moment, unless it was changed in front of it and changed back behind.) Threads change tasks as often as they like: of the
numbers only the order counts, so there is an end all the same.

With `held` another thread takes over what the one has while a task runs there (`pion_aio_held.h`), as often as you like: that task goes on by itself,
and later lies among the others again. In this setup the one that is taken over from may also find no thread, and all is as before. What a
look finds where the thread before kept its task it may take for anything.

  pion_aio_tasks_model.py                 all setups, and each fix taken back in turn, which has to be found
  pion_aio_tasks_model.py <setup> [fix]   one of them, with the shortest way there
"""
import sys, time

F, Q, IDLER = 1, 2, 3 # the task, any other one, and where a thread sleeps when its last task is over or may be taken along
SETUPS = {
    'one':   dict(threads=1),
    'two':   dict(threads=2), # each may take the task along
    'first': dict(threads=1, first=True), # `F` is what the thread does outside of tasks
    'held':  dict(threads=1, held=True),  # another thread takes over from the one, while `F` runs there or while it waits
}
# each is one thing the code does; without it the model has to find a place that is wrong: in the setup named here
FIXES = {
    'says':     ('one', 'a thread says to which one it goes (`cur`) before it goes there'),
    'there':    ('one', 'but which task it runs (`t_task`) it writes only once it is there'),
    'first':    ('one', 'the copy begins with what the thread has counted'),
    'cur':      ('one', 'then it asks whether the thread is at another one'),
    'runs':     ('one', 'and whether it has come there: until then nobody knows where the one before stopped'),
    'cur2':     ('one', 'and at its end again whether it is at another one'),
    'runs2':    ('one', 'and has come there'),
    'then':     ('one', 'in this order'),
    'switches': ('one', 'and whether it has counted another switch (`switches`)'),
    'enters':   ('one', 'or, for one that sleeps in the kernel, that it is through with that (`enters`)'),
    'awake':    ('one', 'a thread that slept there says that it is awake before it counts'),
    'number':   ('two', 'a thread writes a number into each task that it runs (`nth`), and no other thread has the same'),
    'after':    ('two', 'it does so behind `cur` and `switches`'),
    'here':     ('two', 'the copy asks whether that is the number of the thread it is at'),
    'nth':      ('two', 'and whether it still is at the end'),
    'idler':    ('first', 'only from a task a thread goes to the idler. So what it did outside of them lies still there, though it runs none'),
    'left':     ('held', 'whoever takes over writes `NUMBERS` for that number into the task that goes on by itself'),
    'taken':    ('held', 'and counts that as a switch'),
    'early':    ('held', 'both before it says that the thread is at another one (`cur`)'),
    'whose':    ('held', 'it also says where that thread keeps which task it runs (`sched.runs`), which is another place now'),
}

# A state is (threads, f, look).
#   thread: the steps that are to come, each group in any order; on whose stack it is; `cur`; `*runs`; and to whom it goes
#   f:      `on`, `nth`, `at`, the two words, the number of this rest or, while it runs, of the next one, and how it rests, 0: it runs
#   look:   the piece, and which of it are copied; `switches` and `enters` (1: still the same, 0: not any more, 2: that does not matter);
#           `cur`, `*runs` and `nth`; `at` and the words; the first rest that it could see; and whether `runs`, as it was read, still is so
STEPS = {'c': 'says to whom it goes', 's': 'counts that', 'n': 'writes its number', 'a': 'writes where it stops', 'j': 'goes there',
         'r': 'writes which task it runs', 'z': 'falls asleep', 'w': 'says that it is awake', 'e': 'counts that', 'o': 'ends its task',
         'low': 'writes to the stack', 'high': 'writes to the stack above', 't': 'takes the task along', 'x': 'loses the others to a new one',
         'u': 'writes NUMBERS into the held task', 'v': 'says that it is at none', 'p': 'says where it keeps which task it runs',
         'k': 'keeps them all, since there is no new one', 'b': 'writes where the held task stops', 'i': 'has it among the others again'}
RESTS, SLEEPS, ALONE, STOPS = 1, 2, 3, 4 # the last two: it goes on by itself, or is about to end that
OTHERS = -1 # where another one sleeps
ANYTHING = -2 # what lies where a thread kept its task that has lost the others
class Model:
    def __init__(self, threads, first=False, held=False, off=()):
        self.threads, self.several, self.first, self.held, self.has = threads, threads > 1 or held, first, held, {fix: fix not in off for fix in FIXES}
        self.t = {F: 0 if first else F, Q: Q, IDLER: 0} # what `t_task` is there
        has = self.has
        self.front = 'c' * has['says'] + 's' + 'r' * (not has['there'])
        self.back = 'c' * (not has['says']) + 'r' * has['there']
        self.wakes = ('w', 'e') if has['awake'] else ('e', 'w')
        counts, who = ('switches', 'enters'), [('asleep', 'whose')[:1 + held], ('cur',), ('runs',)]
        front = ([counts] + who if has['first'] else who + [counts]) + [('at', 'on', 'nth')[:1 + 2 * self.several], ('low', 'high')]
        rear = [('cur',)] * has['cur2'] + [('runs',)] * has['runs2']
        self.pieces, self.rear = front + [('nth',)] * self.several + (rear if has['then'] else rear[::-1]) + [counts], len(front)
        self.start = ((((), F, F, self.t[F], 0),) + (((), Q, Q, Q, 0),) * (threads - 1), (0, 1, 0, 0, 0, 1, 0), None)

    @staticmethod
    def plain(st):
        """The same with the smallest numbers for its rests that have this order."""
        T, f, k = st
        ns = sorted({x for x in f[2:6] + (k[7:11] if k else ()) if x is not None and x >= 0})
        if ns[-1] == len(ns) - 1: return st
        to = {n: i for i, n in enumerate(ns)}
        to[None], to[OTHERS] = None, OTHERS
        return T, f[:2] + tuple([to[x] for x in f[2:6]]) + f[6:], k and k[:7] + tuple([to[x] for x in k[7:11]]) + k[11:]

    def next(self, st):
        """All that may come next: who, what, the state, and whether a place that is told then is right."""
        T, f, k = st
        for x in range(self.threads):
            for what, t, g in self.thread(x, T[x], f):
                l = k
                if k and not x and what == 's' and k[2] == 1: l = self.kept(k[:2] + (0,) + k[3:])
                if k and not x and what == 'e' and k[3] == 1: l = self.kept(k[:3] + (0,) + k[4:])
                if k and what == 'p' and self.has['whose'] and k[11]: l = k[:11] + (0,)
                yield x, what, (T[:x] + (t,) + T[x + 1:], g, l), None
            if f[6] == RESTS and f[0] != x and not any(t[4] == F for t in T): yield x, 't', (T, (x,) + f[1:], k), None
        for what, l, right in self.look(T[0], f, k): yield 'look', what, (T, f, l), right

    def thread(self, x, t, f):
        """What thread `x` may do next: what, the thread, and the task."""
        todo, here, cur, runs, to = t
        on, nth, at, low, high, n, rests = f
        ready = low == high == n
        if rests == ALONE and ready: yield 'b', t, (on, nth, None, low, high, n, STOPS)
        if rests == STOPS: yield 'i', t, (on, nth, n, low, high, n, RESTS)
        if self.held and not todo and (here == Q or here == F and not rests):
            left = 'u' * (here == F and self.has['left']) + 's' * self.has['taken']
            yield 'x', (tuple([x for x in ((left, 'vp') if self.has['early'] else (left + 'vp',)) if x]), 0, cur, runs, 0), f[:6] + (ALONE,) if here == F else f
        if self.held and todo == ('vp',) and rests == ALONE and cur == F: yield 'k', ((), F, F, F, 0), (on, 1) + f[2:6] + (0,)
        if here == F and not rests or rests == ALONE: # each word in two steps; what lies there in between is of no rest
            if low != n: yield 'low', t, (on, nth, at, n if low is None else None, high, n, rests)
            if high != n: yield 'high', t, (on, nth, at, low, n if high is None else None, n, rests)
        goes = [(todo, to)]
        if not todo:
            goes = []
            for y in (F, Q, IDLER):
                if y == F and (here == F or on != x or rests != RESTS): continue
                if y == IDLER and not (self.first and (here == Q or here == F and not self.has['idler'])): continue
                number = 'n' * (self.several and y == F)
                todo = (self.front, number) if self.has['after'] else (self.front + number,)
                goes.append((tuple([x for x in todo + ('a' * (here == F), 'j', self.back) if x]), y))
            if self.first and here == runs == Q: yield 'o', ((), here, cur, 0, 0), f
            if here and (here != F or ready): yield 'z', (self.wakes, here, cur, runs, 0), f[:6] + (SLEEPS,) if here == F else f
        for todo, y in goes:
            for step in todo[0]:
                left = todo[0].replace(step, '')
                then = (left,) * bool(left) + todo[1:]
                g, now, was, r = f, here, cur, runs
                if step == 'c': was = y
                elif step == 'n': g = (on, 1 + x * self.has['number']) + f[2:]
                elif step == 'a': g = (on, nth, None, low, high, n, 0)
                elif step == 'r': r = self.t[y] if runs != ANYTHING else runs
                elif step == 'u': g = (on, 9) + f[2:]
                elif step == 'v': was = 0
                elif step == 'p': r = 0 if self.has['whose'] else ANYTHING
                elif step == 'j':
                    if here == F and not ready: continue
                    if here == F: g = (on, nth, n, low, high, n, RESTS)
                    if y == F: g = (on, nth, at, low, high, n + 1, 0)
                    now = y
                elif step in 'we' and here == F and not then: g = f[:5] + (n + 1, 0)
                yield step, (then, now, was, r, y if then else 0), g

    @staticmethod
    def kept(k):
        """The look without what it will not ask any more. None: it is not content with this copy."""
        if not k[2] or k[4] == F and not k[3]: return None
        return k[:3] + (2,) + k[4:] if k[4] and k[4] != F else k

    def look(self, t, f, k):
        """What the look copies next, in the order of `look_add`; and behind the last piece what `look_judge` says."""
        if not k:
            yield 'begins', (0, 0, 2, 2, 0, None, 0, None, None, None, f[5], 1), None
            return
        todo, here, cur, runs, to = t
        has, (piece, mask) = self.has, k[:2]
        words = self.pieces[piece]
        is_there = lambda at, runs: runs != self.t[F] or self.first and at == IDLER
        for i, w in enumerate(words):
            if mask >> i & 1: continue
            l = list(k)
            l[1] = mask | 1 << i
            if w in ('runs', 'runs2') and not k[11]: runs = ANYTHING
            if l[1] == (1 << len(words)) - 1: l[:2] = piece + 1, 0
            if piece < self.rear:
                if w == 'switches': l[2] = 1 if has[w] else 2
                elif w == 'enters': l[3] = 1 if has[w] else 2
                elif w == 'asleep': l[7] = None if 'w' not in todo else f[5] if here == F else OTHERS
                elif w == 'whose': l[11] = 1
                elif w == 'cur':
                    if cur == F and l[7] is None and has[w]: continue # it runs
                    l[4] = cur
                    if cur != F: l[7] = None
                elif w == 'runs':
                    if k[4] != F and not is_there(k[4], runs) and has[w]: continue
                    if k[4] != F: l[4] = Q
                elif w == 'on' and f[0]: continue # it is elsewhere
                elif w == 'nth':
                    if f[1] != 1 and has['here']: continue
                    l[6] = f[1]
                elif w == 'at' and k[4] != F: l[7] = f[2]
                elif w == 'low': l[8] = f[3]
                elif w == 'high': l[9] = f[4]
            elif w == 'nth' and f[1] != k[6] and has[w]: continue
            elif w == 'cur' and k[4] != F:
                if cur == F: continue
                l[4] = cur
            elif w == 'runs' and k[4] != F and not is_there(k[4] if has['then'] else cur, runs): continue
            l = self.kept(tuple(l))
            if not l: continue
            if l[0] < len(self.pieces): yield w, l, None
            else: yield w, None, l[7] == l[8] == l[9] and l[7] is not None and l[7] >= l[10]

    def run(self, show=False):
        """How many states there are, how many places were told, and the way to one that is wrong."""
        seen, todo, told = {self.start: None}, [self.start], 0
        while todo:
            then = []
            for st in todo:
                for who, what, s, right in self.next(st):
                    if right is False: return len(seen), told, self.way(seen, st) + [(who, what, st)]
                    told += right is True
                    s = self.plain(s)
                    if s not in seen:
                        seen[s] = (st, who, what) if show else None
                        then.append(s)
            todo = then
        return len(seen), told, None
    @staticmethod
    def way(seen, st):
        w = []
        while seen[st]: before, who, what = seen[st]; w.append((who, what, st)); st = before
        return w[::-1]

def one(setup, off=(), show=False):
    t = time.time()
    n, told, way = Model(**SETUPS[setup], off=off).run(show)
    print(f'{setup:6} {"without " + off[0] if off else "as it is":18} {n:9} states {time.time() - t:5.1f} s  ' + ('a place is wrong' if way else f'holds, with {told} places'), flush=True)
    for who, what, (T, f, k) in way if show and way else ():
        said = f'the look: {what}' if who == 'look' else f'thread {who} {STEPS[what]}'
        print(f'    {said:36} `at` and the words: {f[2:5]}, {"rest" if f[6] else "runs until"} {f[5]}' + (f'; copied: {k[7:10]}' if k else ''))
    return bool(way)

if __name__ == '__main__':
    import multiprocessing as mp
    a = sys.argv[1:]
    if a: sys.exit(one(a[0], tuple(a[1:2]), True))
    jobs = [(s, ()) for s in SETUPS] + [(FIXES[f][0], (f,)) for f in FIXES]
    with mp.get_context('fork').Pool(min(4, mp.cpu_count()), maxtasksperchild=1) as p: r = p.starmap(one, jobs, chunksize=1)
    fail = [f'{s} {"without " + off[0] if off else "as it is"}' for (s, off), wrong in zip(jobs, r) if wrong != bool(off)]
    print('NOT AS IT HAS TO BE: ' + ', '.join(fail) if fail else 'all as it has to be')
    sys.exit(bool(fail))
