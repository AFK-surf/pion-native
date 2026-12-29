#!/usr/bin/env python3
"""Every order in which a few tasks and threads can get one `Mutex` (`pion_aio_waits.h`, "Who gets it next").

All who wait for it stand in line, each until it has the lock. `comes` was called last and is on its way, `next` is where whoever lets go of the lock goes on to look for one to
call. It is the turn of `comes`, or if there is none of `next`: so one that came in vain, and stands in line again as one that is not called, has its turn before all that came later.
Whoever lets go of the lock calls the next one, unless `comes` is still on its way, and one more for each that is late (`is_absent`). Until the one whose turn it is is there others
may take the lock, so now and then it is kept for it (`sure`), from everybody but those who wait for longer, and only for a moment (`near`). And a task that has let go of a lock in
this turn stands behind those that were called at its thread and are not there, since these wait for nothing else (`gives_way`). Whether it asks for that before it stands in line at
all goes by how long they have waited (`+others`: and whether they were called for this lock or for another one).

All of one thread that are called while none of them is there are a wave. Once one of them is there nobody else of that thread is called until all are, but for one that came in vain.
Who is passed over for that is looked at again then: `over` is the first one of these. A task that is called may come along to the thread that calls it, but not where each holds
something else (`+bound`). A thread without tasks looks for itself now and then, too: what comes of that is no other state than if it came just then, so it is not here.

What is to hold:
- One has the lock at a time, and nobody is called who is not asleep in line.
- `comes` was called. Nobody before `next` still has to be, but for those that were passed over, and none of these stands before `over`.
- Nobody is forgotten: from each state on there is a way to one where all are through. The lock is never free with somebody asleep in line whom nobody will call.
- That holds without the watch, too, unless they wait for each other in another way as well: a task that goes round until another one is through keeps its thread
  from whoever is first in line there. Then it takes the watch, which goes on to the next one as well. And what was in the `Mutex` before goes behind the unlock, but
  before anybody is called: if that waits for one who stands in line only the watch can call that one.

One step is one access to what they share: a try, the runtime's unlock, the look whether anybody waits behind that, and what is done with the shard's lock (`mu`)
piece by piece, since tries and unlocks come without it. Whatever depends on time or on the rest of the program is left open, so all of it is tried: when it is time to
keep the lock and when that is over, when one is late, whether a thread seems to have nothing to do, whether the one that is called comes along to the thread that calls
it, how often one looks on, whether a look at `sure` tells what was before, whether a task that is bound gives the others of its thread away, whether who came in vain
stays there for a while (`mutex_stays`), and when the watch looks.

  pion_aio_lock_model.py                 all setups, and each fix taken back in turn, which has to be found (minutes)
  pion_aio_lock_model.py <setup> [fix]   one of them, with the way there; -<setup> without the watch. `long` takes 8 GiB, and goes by itself with it
  pion_aio_lock_model.py fixes           only the fixes
"""
import sys, time

# One letter for each: tasks of the thread `a` or `b`, `P` a thread without tasks. `turns`: so often each wants the lock. `gives`: a task may go on without the others
# of its thread. `spins`: this one, a task, does not want the lock but goes round until the last one is through. `sets`: what this one replaces waits for that, each time.
SETUPS = {
    'one':    dict(who='aaa', turns=2),
    'two':    dict(who='ab', turns=3),
    'plain':  dict(who='PP', turns=3),
    'beside': dict(who='aP', turns=3),
    'rest':   dict(who='PPP', turns=2),
    'three':  dict(who='aab', turns=2),
    'each':   dict(who='abP', turns=2),
    'four':   dict(who='aabP', turns=1),
    'gives':  dict(who='ab', turns=2, gives=True),
    'mixed':  dict(who='aaP', turns=1, gives=True),
    'spins':  dict(who='aaP', turns=2, spins=1),
    'after':  dict(who='aaP', turns=2, spins=1, first=True),
    'after2': dict(who='aabP', turns=1, spins=1, first=True),
    'spinsb': dict(who='aab', turns=2, spins=1),
    'afterb': dict(who='aab', turns=2, spins=1, first=True),
    'wave':   dict(who='aaab', turns=1),
    'waveP':  dict(who='aaaP', turns=1),
    'waves':  dict(who='aabb', turns=1),
    'sets':   dict(who='aP', turns=2, sets=0),
    'setsP':  dict(who='Pa', turns=2, sets=0),
    'setsb':  dict(who='ab', turns=2, sets=0),
    'sets2':  dict(who='aab', turns=(1, 1, 2), sets=0),
    'sets3':  dict(who='abP', turns=1, sets=0),
    'long':   dict(who='aaab', turns=(1, 1, 1, 2)),
    'longP':  dict(who='aaaP', turns=(1, 1, 1, 2)),
}
# each is one thing the code does; without it the model has to find a state that must not be: in the setup named here
FIXES = {
    'last':   ('two',    'who lets go of it looks for others behind that, not before'),
    'again':  ('two',    'who comes into line tries again there'),
    'leaves': ('two',    'who gets it by itself leaves the line'),
    'itself': ('two',    'what is kept for one is not kept from that one'),
    'vain':   ('two',    'who came in vain is called again'),
    'back':   ('each',   'before all that came later'),
    'clears': ('two',    'and is not on its way any more'),
    'tries':  ('beside', 'who stayed there in vain tries again with the lock of the line'),
    'stays':  ('beside', 'who stays there counts as called'),
    'mine':   ('each',   'who stays there does not take the turn of one before it that came in vain'),
    'this':   ('two',    'a task is refused only while it is somebody\'s turn at this very lock, whoever was called at its thread for another one'),
    'over':   ('long',   'who was passed over is looked at again once the wave is there'),
    'watch':  ('spinsb', 'the watch goes on without one that does not come'),
    'next':   ('spinsb', 'and calls the next one then'),
    'near':   ('wave',   'who came in vain is not passed over'),
    'left':   ('setsb',  'the watch calls one as well where nobody is on the way and nobody has the lock'),
}
(IDLE, TRY, ASKS, ASKED, KEPT, LOOKS, STAYS, WAITS, TO_LINE, IN_LINE, SECOND, SLEEPS, LEAVES, HAS, UNLOCKS, QUIET, GONE, OLD, CALLS, CALLED, SPINS, OVER) = range(22)
NAMES = 'idle tries asks asked kept looks stays waits to_line in_line second sleeps leaves has unlocks quiet gone old calls called spins over'.split()
# `line`: all that wait, as they came. `counts`: the thread where one was called, until it is there. `waved`: it belongs to a wave there. `shut`: the threads where one of those is there
KEYS = ('pc', 'on', 'left', 'woken', 'near', 'counts', 'line', 'comes', 'next', 'sure', 'owner', 'mu', 'runs', 'alone', 'just', 'waved', 'shut', 'over')
OTHERS = '+others' in sys.argv  # the count of those that were called at a thread is over all locks
if OTHERS: sys.argv.remove('+others')
BOUND = '+bound' in sys.argv  # each task holds something else as well, and no other thread may go on with it
if BOUND: sys.argv.remove('+bound')


def put(t, i, v):
    return t[:i] + (v,) + t[i + 1:]


class Wrong(Exception):
    pass


def behind(line, i):
    j = line.index(i) + 1
    return line[j] if j < len(line) else -1


def steps(st, who, fix, gives, spins, watch, first=False, sets=-1):
    """All that can come next."""
    pc, on, left, woken, near, counts, line, comes, nxt, sure, owner, mu, runs, alone, just, waved, shut, over = st
    n, out = len(pc), []

    def go(**k):
        o = [k.get(x, y) for x, y in zip(KEYS, st)]
        for j in range(n):  # who has just let go of it, until it stops
            if o[14][j] and not o[12][j]:
                o[14] = put(o[14], j, 0)
        out.append(tuple(o))

    def place(i):
        if i not in line:
            raise Wrong('one is looked for that has left the line')
        return line.index(i)

    def there(i):  # `is_there`
        k = dict(counts=put(counts, i, 0))
        if not waved[i]:
            return k
        s, k['waved'] = counts[i], put(waved, i, 0)
        if any(waved[j] and counts[j] == s for j in range(n) if j != i):
            return dict(k, shut=tuple(sorted(set(shut) | {s})))
        k['shut'] = tuple(x for x in shut if x != s)
        if over >= 0 and fix != 'over':
            k.update(over=-1, next=over if nxt < 0 or place(over) < place(nxt) else nxt)
        return k

    def served(i):  # `lock_served`: it leaves the line
        if i not in line:
            return {}
        k = there(i)
        nx, ov = k.get('next', nxt), k.get('over', over)
        if ov == i:
            raise Wrong('one that was passed over leaves the line')
        to = comes if comes >= 0 else nx
        rest = tuple(j for j in line if j != i)
        return dict(k, line=rest, sure=0 if not rest or to < 0 or line.index(i) <= line.index(to) else sure, comes=-1 if comes == i else comes,
                    next=behind(line, i) if nx == i else nx, over=ov, near=put(near, i, 0))

    def kept(i):  # `is_kept`: from `i`, for another one. All that may come out
        to = comes if comes >= 0 else nxt
        if fix == 'this' and just[i]:
            return (True, False)
        if to < 0 or to == i and fix != 'itself':
            return (False,)
        if i in line and line.index(i) < line.index(to):
            raise Wrong('one asks whose turn is before that of the next one')
        if just[i] and any(counts[j] == 1 + on[i] for j in line):  # `gives_way`
            return (True,)
        return (True, False) if sure and near[to] or OTHERS and just[i] else (False,)

    def is_thread(i):
        return who[i] == 'P' or alone[i]

    def absent(by, k, p, now):  # `is_absent`. `now`: it was called by this very one
        if not is_thread(p):
            if by is not None and not is_thread(by) and k['on'][p] == k['on'][by]:
                return (False,)
            return (True, False)
        return (False,) if now else (True, False)

    def called(k, p, s):  # `is_called`: at thread s
        k, s = dict(k, counts=put(k['counts'], p, 1 + s)), 1 + s
        w = put(k['waved'], p, 1)
        if not any(x and k['counts'][j] == s for j, x in enumerate(k['waved']) if j != p):
            ways = [dict(k, waved=w, shut=tuple(x for x in k['shut'] if x != s))]
        else:
            ways = [k if s in k['shut'] else dict(k, waved=w)]
        return ways + [k] if OTHERS and ways[0] is not k else ways  # another lock has the wave there

    def passed(k, p):  # `is_passed`
        return not is_thread(p) and not (k['near'][p] and fix != 'near') and 1 + k['on'][p] in k['shut']

    def calls(by, k, now=-1):  # the loop of `line_calls`. `by`: who has let go of the lock, None: the watch
        if k['next'] < 0 or k['comes'] >= 0 and True not in absent(by, k, k['comes'], k['comes'] == now):
            return [dict(k, comes=k['comes'] if k['comes'] >= 0 else line[0] if k['woken'][line[0]] else -1)]
        may = [] if k['comes'] < 0 or False not in absent(by, k, k['comes'], k['comes'] == now) else [k]
        p = k['next']
        k = dict(k, next=behind(line, p))
        if k['woken'][p]:
            return may + calls(by, k, now)
        if pc[p] != SLEEPS:
            raise Wrong('one is called that is not asleep')
        if passed(k, p):
            return may + calls(by, dict(k, over=p if k['over'] < 0 else k['over']), now)
        k = dict(k, comes=p, woken=put(k['woken'], p, 1))
        if is_thread(p):
            return may + calls(by, dict(k, near=put(k['near'], p, 1)), p)
        here = by is not None and not is_thread(by)
        ways = called(k, p, on[p])
        if not here or on[p] != on[by]:
            ways += [dict(w, near=put(k['near'], p, 1)) for w in ways]  # its thread has nothing to do
            if here and not BOUND and (max(spins, sets) < 0 or p not in (spins, sets, n - 1)):  # who goes round and the one it waits for stay apart: at one thread neither would get on
                ways += called(dict(k, on=put(k['on'], p, on[by])), p, on[by])  # it comes along
        for w in ways:
            may += calls(by, w, p)
        return may

    def line_calls(by):
        k = dict(on=on, woken=woken, near=near, counts=counts, comes=comes, next=nxt, waved=waved, shut=shut, over=over)
        return calls(by, k)

    if mu < 0 and line and fix != 'mine':
        late = line[place(over):] if over >= 0 else ()
        if comes >= 0 and not woken[comes]:
            raise Wrong('the one that comes was not called')
        if any(not woken[j] and j not in late for j in (line[:line.index(nxt)] if nxt >= 0 else line)):
            raise Wrong('one before the next one has to be called')
    busy = {on[j] for j in range(n) if runs[j]}
    for i in range(n):
        at, own = pc[i], is_thread(i)  # a thread by itself
        if at == OVER:
            continue
        if not runs[i] and not own:  # a task goes on once no other one does at its thread
            if (at != SLEEPS or woken[i]) and on[i] not in busy:
                go(runs=put(runs, i, 1))
            continue
        rest = runs if own else put(runs, i, 0)
        if at == IDLE:
            if i == spins and (not first or left[i] < max(left)):
                go(pc=put(pc, i, SPINS))
            elif left[i]:
                go(pc=put(pc, i, TRY))
            else:
                go(pc=put(pc, i, OVER), runs=rest)
        elif at == SPINS:
            if pc[-1] == OVER:
                go(pc=put(pc, i, OVER), runs=rest)
        elif at == TRY:
            go(pc=put(pc, i, HAS), owner=i) if owner < 0 else go(pc=put(pc, i, LOOKS))
            if sure or any(c == 1 + on[i] for c in counts) or OTHERS:
                go(pc=put(pc, i, ASKS))
        elif at == ASKS:  # `mutex_asks`
            if mu < 0:
                go(pc=put(pc, i, ASKED), mu=i)
        elif at == ASKED:
            if owner >= 0:
                go(pc=put(pc, i, LOOKS), mu=-1)
            else:
                for is_kept in kept(i):
                    if is_kept:
                        go(pc=put(pc, i, KEPT), owner=i)
                    else:
                        go(pc=put(pc, i, HAS), owner=i, mu=-1)
        elif at == KEPT:  # so it lets go of it again. Nobody came into line since
            go(pc=put(pc, i, LOOKS), owner=-1, mu=-1)
        elif at == LOOKS:
            if owner < 0:
                go(pc=put(pc, i, LEAVES if i in line else HAS), owner=i)
            go(pc=put(pc, i, TO_LINE))
            if woken[i] and not own:
                go(pc=put(pc, i, STAYS))
            if gives and not own and (i not in line or mu < 0):
                go(pc=put(pc, i, TRY), alone=put(alone, i, 1), on=put(on, i, 100 + i), runs=put(runs, i, 0), woken=put(woken, i, 0), **served(i))
        elif at == STAYS:  # `mutex_stays`: the lock is kept for it. Nobody has to call it
            if mu < 0:
                to = comes if comes >= 0 or fix == 'mine' else nxt
                if to < 0 or line.index(i) <= line.index(to):
                    go(pc=put(pc, i, WAITS), sure=1, near=put(near, i, 1), comes=i, woken=put(woken, i, 0) if fix == 'stays' else woken)
                else:
                    go(pc=put(pc, i, TO_LINE))
        elif at == WAITS:
            if owner < 0:
                go(pc=put(pc, i, LEAVES), owner=i)
            if fix == 'tries':
                go(pc=put(pc, i, SLEEPS), woken=put(woken, i, 0), comes=-1 if comes == i else comes, next=i if nxt < 0 or line.index(i) < line.index(nxt) else nxt, runs=rest)
            else:
                go(pc=put(pc, i, TO_LINE))
        elif at == TO_LINE:
            if mu < 0:
                go(pc=put(pc, i, IN_LINE), mu=i)
        elif at == IN_LINE:  # `mutex_has`
            if i not in line:
                go(pc=put(pc, i, SECOND), line=line + (i,), next=nxt if nxt >= 0 else i)
            elif woken[i] and fix != 'vain':
                j, k = line.index(i), there(i)
                nx = k.get('next', nxt)
                go(**dict(k, pc=put(pc, i, SECOND), near=put(near, i, 1), woken=put(woken, i, 0), comes=-1 if comes >= 0 and j <= line.index(comes) and fix != 'clears' else comes,
                          next=i if nx < 0 or j < line.index(nx) and fix != 'back' else nx))
            else:
                go(pc=put(pc, i, SECOND), **there(i))
        elif at == SECOND:
            for is_kept in kept(i):
                if owner >= 0 or fix == 'again' or is_kept:
                    go(pc=put(pc, i, SLEEPS), mu=-1, runs=rest, woken=put(woken, i, 2) if woken[i] else woken)  # 2: it is taken as called, but it is not
                else:
                    go(pc=put(pc, i, HAS), owner=i, mu=-1, woken=put(woken, i, 0), **served(i))
        elif at == SLEEPS:
            if woken[i] == 1:
                go(pc=put(pc, i, LOOKS))
        elif at == LEAVES:  # `park_over`
            if fix == 'leaves':
                go(pc=put(pc, i, HAS))
            elif mu < 0:
                go(pc=put(pc, i, HAS), woken=put(woken, i, 0), **served(i))
        elif at == HAS:
            if owner != i:
                raise Wrong('two have it')
            if fix == 'last':
                go(pc=put(pc, i, UNLOCKS if line else QUIET), left=put(left, i, left[i] - 1))
            else:
                go(pc=put(pc, i, GONE), left=put(left, i, left[i] - 1), owner=-1)
        elif at in (UNLOCKS, QUIET):  # only without `last`
            go(pc=put(pc, i, CALLS if at == UNLOCKS else IDLE), owner=-1)
        elif at == GONE and i == sets:
            go(pc=put(pc, i, OLD))
        elif at == GONE or at == OLD and pc[-1] == OVER:
            go(pc=put(pc, i, CALLS if line else IDLE))
        elif at == CALLS:
            if mu < 0:
                go(pc=put(pc, i, CALLED), mu=i)
        elif at == CALLED:  # `next_called`
            k = dict(pc=put(pc, i, IDLE), mu=-1, just=just if own or not line else put(just, i, 1))
            for m in line_calls(i) if line else ({},):
                if line and m['comes'] < 0:
                    raise Wrong('somebody has let go of it, and nobody is on the way')
                go(**k, **m)
                if line and not sure:
                    go(**k, **m, sure=1)
    if watch and mu < 0 and comes >= 0 and fix != 'watch':  # `locks_seen`
        for m in line_calls(None) if fix != 'next' else (dict(comes=-1, sure=0),):
            go(**m)
    elif watch and mu < 0 and line and owner < 0 and fix not in ('watch', 'next', 'left'):  # `is_left`: it takes the lock, with that of the line
        go(owner=n, mu=n)
    elif mu == n and owner == n:
        go(owner=-1)
    elif mu == n:  # by now somebody else may have it
        for m in line_calls(None):
            go(mu=-1, **m)
    return out


def explore(who, turns, fix=None, gives=False, spins=-1, watch=True, first=False, sets=-1):
    """What is wrong, if anything is, the state where it is, and from where each one was reached."""
    n = len(who)
    none = (0,) * n
    start = ((IDLE,) * n, tuple(100 + i if x == 'P' else ord(x) - ord('a') for i, x in enumerate(who)), turns if isinstance(turns, tuple) else (turns,) * n, none, none, none, (), -1, -1, 0, -1, -1, none, none, none, none, (), -1)
    seen, todo, before, good = {start: None}, [start], {}, []
    while todo:
        st = todo.pop()
        try:
            out = steps(st, who, fix, gives, spins, watch, first, sets)
        except Wrong as e:
            return str(e), st, seen
        if all(p == OVER for p in st[0]):
            good.append(st)
        for o in out:
            before.setdefault(o, []).append(st)
            if o not in seen:
                seen[o] = st
                todo.append(o)
    ends = set(good)
    while good:
        for a in before.get(good.pop(), ()):
            if a not in ends:
                ends.add(a)
                good.append(a)
    for st in seen:  # the first one that was found
        if st not in ends:
            return 'some are forgotten', st, seen
    return None, None, seen


def show(seen, st):
    way = []
    while st is not None:
        way.append(st)
        st = seen[st]
    for pc, on, left, woken, near, counts, line, comes, nxt, sure, owner, mu, runs, alone, just, waved, shut, over in way[::-1]:
        print('  ' + ' '.join('%-18s' % ('%s@%s%s%s%s%s' % (NAMES[p], on[i], ' on' if runs[i] or alone[i] else '', ' called' if woken[i] else '', ' near' if near[i] else '', ' just' if just[i] else '') + (' waved' if waved[i] else '')) for i, p in enumerate(pc)),
              'line', list(line), 'comes', comes, 'next', nxt, 'over', over, 'shut', [x - 1 for x in shut], 'sure' if sure else '', 'has it', owner, 'mu', mu)


def tried(name, fix, watch=True):
    if fix:  # the watch hides most of them, only later than anybody should wait
        watch = fix in ('next', 'left')
    return explore(fix=fix, watch=watch, **SETUPS[name])


def main(args):
    bad = 0
    if args and args[0] != 'fixes':
        name, fix = args[0].lstrip('-'), args[1] if len(args) > 1 else None
        t = time.time()
        what, st, seen = tried(name, fix, args[0] == name)
        print('%s: %d states, %.0f s, %s' % (args[0], len(seen), time.time() - t, what or 'as it should be'))
        if what:
            show(seen, st)
        return bool(what)
    for name, setup in SETUPS.items() if not args else ():
        for watch in (False, True):
            if not watch and ('spins' in setup or 'sets' in setup) or watch and name == 'long':
                continue
            t = time.time()
            what, st, seen = explore(watch=watch, **setup)
            print('%-8s%-14s %8d states, %4.1f s: %s' % (name, '' if watch else 'without watch', len(seen), time.time() - t, what or 'as it should be'), flush=True)
            if what:
                bad = 1
                show(seen, st)
    for fix, (name, why) in FIXES.items():
        what = tried(name, fix)[0]
        print('without `%s` (%s): %s' % (fix, why, what or 'NOTHING FOUND'), flush=True)
        bad |= not what
    return bad


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
