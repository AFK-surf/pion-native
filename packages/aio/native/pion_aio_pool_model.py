#!/usr/bin/env python3
"""Every order in which the threads of an `Io`'s pool can be called, come, look on and take what lies there (`pool_calls`, `pool_looks`), and in which another
one begins in the place of one that is held up (`pool_minds`).

What is to hold: nothing lies there for good while a thread sleeps or one more could be started, also where what a thread took never ends.
Only one looks on at a time. And once all is done no more threads are left than `most`, but for those that are held up for good.

One step is what somebody does with the lock, or one call for a thread, which comes behind that. Who is called may come late, and then
whoever brings something may call another one or not. Who has the lock first is up to the system, a thread may wake for no reason, and
what lies there may be taken off the list by a cancel. Time is not in it: whoever looks who is held up may do so at any moment.

  pion_aio_pool_model.py          all setups, and each fix taken back in turn, which has to be found
  pion_aio_pool_model.py <fix>    the shortest way there
"""
import itertools, sys

SLEEPS, CALLED, NEW, LOOKS, WORKS, STUCK = 'sleeps', 'called', 'new', 'looks on', 'works', 'never ends'
ASLEEP, TOLD, MINDS = 0, 1, 2 # the one that looks who is held up. TOLD: somebody is about to call it
FIXES = {
    'come': 'whoever was called says that it is there (`comes = 0`)',
    'apart': 'whoever looks on says so in a word of its own (`looks`)',
    'nobody': '`comes` stays 0 where nobody is idle',
    'call-on': 'whoever takes something calls the others for the rest',
    'first': 'and that before it begins',
    'sees': 'whoever looks on takes what came meanwhile',
    'held': 'whoever is held up does not count',
    'tell': 'whoever brings something for which nobody is free has one look for that',
    'stay': 'that one looks again as long as something lies there',
    'back': 'whoever was held up says when that is over, and ends if there are too many',
}
def setups():
    for givers, each, most, sleep, ends, look, odd in itertools.product((1, 2), (1, 2, 3), (1, 2, 3), (0, 1, 2, 3), (1, 0), (0, 1), (0, 1)):
        if sleep <= most and givers * each <= 4 and (ends or most >= givers * each): # else something has to wait for ever
            yield dict(givers=givers, each=each, most=most, sleep=sleep, ends=ends, look=look, odd=odd, more=0)
    for givers, each, most, sleep, ends, look, more in itertools.product((1, 2), (1, 2, 3), (1, 2), (0, 1, 2), (1, 0), (0, 1), (1, 2)):
        if sleep <= most and most < givers * each <= 3 and (ends or most + more >= givers * each):
            yield dict(givers=givers, each=each, most=most, sleep=sleep, ends=ends, look=look, odd=0, more=more)
def search(givers, each, most, sleep, ends, look, odd, more, without=None):
    """(states, the way to one that must not be, or None). A state: what lies there, `comes`, what is left to add and to call for each
    that adds, (what it does, whom it still has to call, how many looks ago it began with that) of each thread, wakes for no reason that
    are left, cancels left, who looks for those that are held up, and `held`. `more`: so many may begin for those, 0: nobody looks"""
    start = (0, 0, (each,) * givers, (0,) * givers, ((SLEEPS, 0, 0),) * sleep, odd, odd, ASLEEP, 0)
    came, todo = {start: None}, [start]
    def pool_comes(comes, threads): return comes or without != 'apart' and any(t[0] == LOOKS for t in threads)
    def free(threads): return sum(t[0] in (SLEEPS, CALLED, LOOKS) for t in threads)
    def calls(lie, comes, threads, limit): # `pool_calls`: what `comes` is then, and how many are to be called
        if pool_comes(comes, threads):
            yield comes, 0
            if limit > 1: return # who takes something does not ask whether the one that comes is late
        n = min(lie, sum(t[0] in (SLEEPS, CALLED) for t in threads))
        yield int(n > 0 or (without == 'nobody' and lie > 0)), min(n, limit)
    def put(threads, i, *t): return threads[:i] + t + threads[i + 1:]
    def comes_to(lie, comes, threads, i): # thread `i` has the lock and is through with what it did
        if lie:
            for now, n in [(comes, 0)] if without == 'call-on' else calls(lie - 1, comes, put(threads, i, (WORKS, 0, 0)), 2):
                yield lie - 1, now, put(threads, i, (WORKS, n, 0))
        else:
            yield 0, comes, put(threads, i, (SLEEPS, 0, 0))
            if look and not pool_comes(comes, put(threads, i, (SLEEPS, 0, 0))): yield 0, int(without == 'apart'), put(threads, i, (LOOKS, 0, 0))
    def called(threads): # which of those that sleep is all the same
        i = next((i for i, t in enumerate(threads) if t[0] == SLEEPS), None)
        return threads if i is None else put(threads, i, (CALLED, 0, 0))
    for state in todo:
        lie, comes, left, due, threads, odd, cancels, minds, held = state
        after, stands = [], True # `stands`: nothing more comes of what somebody is sure to do
        def then(lie=lie, comes=comes, left=left, due=due, threads=threads, odd=odd, cancels=cancels, minds=minds, held=held, sure=True):
            nonlocal stands
            after.append((lie, comes, left, due, tuple(sorted(threads)), odd, cancels, minds, held))
            stands &= not sure or after[-1] == state
        for g in range(givers):
            less = lambda a, n=1: a[:g] + (a[g] - n,) + a[g + 1:]
            if due[g]: then(due=less(due), threads=called(threads))
            elif left[g]: # `pool_add`
                now_there, looks = threads, minds
                if lie + 1 > free(threads):
                    if len(threads) < most + held: now_there += ((NEW, 0, 0),)
                    elif more and minds == ASLEEP and without != 'tell': looks = TOLD
                for now, n in calls(lie + 1, comes, now_there, 1): then(lie + 1, now, less(left), less(due, -n), now_there, minds=looks)
        if minds == TOLD: then(minds=MINDS)
        if minds == MINDS: # `pool_minds`: a look, or it sleeps
            older = tuple((what, n, min(age + 1, 2)) if what in (WORKS, STUCK) else (what, n, age) for what, n, age in threads)
            are = 0 if without == 'held' else min(more, sum(t[2] > 1 for t in older))
            begin = min(lie - free(threads) - sum(t[0] == NEW for t in threads), most + are - len(threads))
            then(threads=older + ((NEW, 0, 0),) * max(begin, 0), held=are, minds=ASLEEP if without == 'stay' else MINDS)
            if lie <= free(threads): then(minds=ASLEEP)
        if lie and cancels: then(lie=lie - 1, cancels=cancels - 1, sure=False)
        for i, (what, n, age) in enumerate(threads):
            if i and threads[i - 1] == threads[i]: continue
            if what == WORKS:
                if n: then(threads=called(put(threads, i, (WORKS, n - 1, age))))
                if not n or without == 'first': # `n`: it calls only when it is through
                    if not ends: then(threads=put(threads, i, (STUCK, 0, age)))
                    if not n and (ends or more):
                        less = held - (age > 1 and held > 0 and without != 'back')
                        if age and without != 'back' and len(threads) > most + less: then(threads=put(threads, i), held=less)
                        else:
                            for s in comes_to(lie, comes, threads, i): then(s[0], s[1], threads=s[2], held=less)
            elif what != STUCK and (what != SLEEPS or odd):
                if what == LOOKS and without == 'sees' and lie: # it sleeps, as if nothing had come
                    then(threads=put(threads, i, (SLEEPS, 0, 0)))
                    continue
                says = without != 'come' if what in (SLEEPS, CALLED) else without == 'apart' and what == LOOKS
                for s in comes_to(lie, 0 if says else comes, threads, i): then(s[0], s[1], threads=s[2], odd=odd - (what == SLEEPS), sure=what != SLEEPS)
        stuck = sum(t[0] == STUCK for t in threads)
        room = most + min(more, stuck) - len(threads)
        if stands and (room < 0 or lie and (room or len(threads) > stuck)) or sum(t[0] == LOOKS for t in threads) > 1 or len(threads) > most + more:
            way = [state]
            while came[way[-1]]: way.append(came[way[-1]])
            return len(came), way[::-1]
        for s in after:
            if s not in came: came[s] = state; todo.append(s)
    return len(came), None
def tell(setup, way):
    print('  ' + ', '.join(f'{k} {v}' for k, v in setup.items()))
    for lie, comes, left, due, threads, _, _, minds, held in way:
        print(f'    {lie} lie there, comes {comes}, still to add {left}, to call {due}, {held} held up, ' + ('nobody looks', 'one is about to be called to look', 'one looks')[minds]
              + ': ' + ', '.join(what + (f' and calls {n}' if n else '') + (f' since {age} looks' if age else '') for what, n, age in threads))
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
