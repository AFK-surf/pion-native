#!/usr/bin/env python3
"""Every order in which the threads of an `Io`'s pool can be called, come, look on and take what lies there (`pool_calls`, `pool_looks`).

What is to hold: nothing lies there for good while a thread sleeps or one more could be started, also where what a thread took never ends.
And only one looks on at a time.

One step is what somebody does with the lock, or one call for a thread, which comes behind that. Who is called may come late, and then
whoever brings something may call another one or not. Who has the lock first is up to the system, a thread may wake for no reason, and
what lies there may be taken off the list by a cancel.

  pion_aio_pool_model.py          all setups, and each fix taken back in turn, which has to be found
  pion_aio_pool_model.py <fix>    the shortest way there
"""
import itertools, sys

SLEEPS, CALLED, NEW, LOOKS, WORKS, STUCK = 'sleeps', 'called', 'new', 'looks on', 'works', 'never ends'
FIXES = {
    'come': 'whoever was called says that it is there (`comes = 0`)',
    'apart': 'whoever looks on says so in a word of its own (`looks`)',
    'nobody': '`comes` stays 0 where nobody is idle',
    'call-on': 'whoever takes something calls the others for the rest',
    'first': 'and that before it begins',
    'sees': 'whoever looks on takes what came meanwhile',
}
def setups():
    for givers, each, most, sleep, ends, look, odd in itertools.product((1, 2), (1, 2, 3), (1, 2, 3), (0, 1, 2, 3), (1, 0), (0, 1), (0, 1)):
        if sleep <= most and givers * each <= 4 and (ends or most >= givers * each): # else something has to wait for ever
            yield dict(givers=givers, each=each, most=most, sleep=sleep, ends=ends, look=look, odd=odd)
def search(givers, each, most, sleep, ends, look, odd, without=None):
    """(states, the way to one that must not be, or None). A state: what lies there, `comes`, what is left to add and to call for each
    that adds, (what it does, whom it still has to call) of each thread, wakes for no reason that are left, cancels left"""
    start = (0, 0, (each,) * givers, (0,) * givers, ((SLEEPS, 0),) * sleep, odd, odd)
    came, todo = {start: None}, [start]
    def pool_comes(comes, threads): return comes or without != 'apart' and any(t[0] == LOOKS for t in threads)
    def calls(lie, comes, threads, limit): # `pool_calls`: what `comes` is then, and how many are to be called
        if pool_comes(comes, threads):
            yield comes, 0
            if limit > 1: return # who takes something does not ask whether the one that comes is late
        n = min(lie, sum(t[0] in (SLEEPS, CALLED) for t in threads))
        yield int(n > 0 or (without == 'nobody' and lie > 0)), min(n, limit)
    def put(threads, i, t): return threads[:i] + (t,) + threads[i + 1:]
    def comes_to(lie, comes, threads, i): # thread `i` has the lock and is through with what it did
        if lie:
            for now, n in [(comes, 0)] if without == 'call-on' else calls(lie - 1, comes, put(threads, i, (WORKS, 0)), 2):
                yield lie - 1, now, put(threads, i, (WORKS, n))
        else:
            yield 0, comes, put(threads, i, (SLEEPS, 0))
            if look and not pool_comes(comes, put(threads, i, (SLEEPS, 0))): yield 0, int(without == 'apart'), put(threads, i, (LOOKS, 0))
    def called(threads): # which of those that sleep is all the same
        i = next((i for i, t in enumerate(threads) if t[0] == SLEEPS), None)
        return threads if i is None else put(threads, i, (CALLED, 0))
    for state in todo:
        lie, comes, left, due, threads, odd, cancels = state
        after = []
        for g in range(givers):
            less = lambda a, n=1: a[:g] + (a[g] - n,) + a[g + 1:]
            if due[g]: after.append((lie, comes, left, less(due), called(threads), odd, cancels))
            elif left[g]: # `pool_add`
                more = threads
                if lie + 1 > sum(t[0] in (SLEEPS, CALLED, LOOKS) for t in threads) and len(threads) < most: more += ((NEW, 0),)
                for now, n in calls(lie + 1, comes, more, 1): after.append((lie + 1, now, less(left), less(due, -n), more, odd, cancels))
        if lie and cancels: after.append((lie - 1, comes, left, due, threads, odd, cancels - 1))
        for i, (what, n) in enumerate(threads):
            if i and threads[i - 1] == threads[i]: continue
            if what == WORKS:
                if n: after.append((lie, comes, left, due, called(put(threads, i, (WORKS, n - 1))), odd, cancels))
                if not n or without == 'first': # `n`: it calls only when it is through
                    if not ends: after.append((lie, comes, left, due, put(threads, i, (STUCK, 0)), odd, cancels))
                    elif not n: after += [(*s[:2], left, due, s[2], odd, cancels) for s in comes_to(lie, comes, threads, i)]
            elif what != STUCK and (what != SLEEPS or odd):
                if what == LOOKS and without == 'sees' and lie: # it sleeps, as if nothing had come
                    after.append((lie, comes, left, due, put(threads, i, (SLEEPS, 0)), odd, cancels))
                    continue
                says = without != 'come' if what in (SLEEPS, CALLED) else without == 'apart' and what == LOOKS
                after += [(*s[:2], left, due, s[2], odd - (what == SLEEPS), cancels) for s in comes_to(lie, 0 if says else comes, threads, i)]
        nobody_goes_on = not any(left) and not any(due) and all(t in ((SLEEPS, 0), (STUCK, 0)) for t in threads)
        if lie and nobody_goes_on and (len(threads) < most or (SLEEPS, 0) in threads) or threads.count((LOOKS, 0)) > 1:
            way = [state]
            while came[way[-1]]: way.append(came[way[-1]])
            return len(came), way[::-1]
        for s in after:
            s = (*s[:4], tuple(sorted(s[4])), *s[5:])
            if s not in came: came[s] = state; todo.append(s)
    return len(came), None
def tell(setup, way):
    print('  ' + ', '.join(f'{k} {v}' for k, v in setup.items()))
    for lie, comes, left, due, threads, _, _ in way:
        print(f'    {lie} lie there, comes {comes}, still to add {left}, to call {due}: ' + ', '.join(what + (f' and calls {n}' if n else '') for what, n in threads))
def main():
    if len(sys.argv) > 1:
        ways = [(s, w) for s in setups() for w in [search(**s, without=sys.argv[1])[1]] if w]
        if ways: tell(*min(ways, key=lambda x: len(x[1])))
        return
    states, wrong = 0, 0
    for s in setups():
        n, way = search(**s)
        states += n
        if way: wrong += 1; tell(s, way)
    print(f'{states} states, {wrong} setups in which it does not hold')
    for fix, what in FIXES.items():
        found = sum(search(**s, without=fix)[1] is not None for s in setups())
        print(f'without "{what}": ' + (f'found in {found} setups' if found else 'NOT FOUND'))
        wrong += not found
    print('all as it has to be' if not wrong else 'WRONG')
    sys.exit(wrong > 0)
if __name__ == '__main__': main()
