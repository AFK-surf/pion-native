#!/usr/bin/env python3
"""Every order in which the threads of `pion_aio_fiber_notes.h`, the system and whoever closes a socket can come one after the other.

There is one slot, and in it one socket after the other. Each thread has a port and a task that waits for the socket, goes on early or
closes it, as it likes, and is over when it likes. A step is one hold of the socket's lock, one call of the system, or one look at a word
that others write. A wait that asks AFD is over at once here: who hears of what there is told in `pion_aio_fiber_afd.h`. A port gives whoever
asks what lies there, however many threads run: `port_new` sees to that.

It has to hold that
  - the system never has to refuse a socket: at one port at a time, and only once the packet with NOTE_GONE was taken at the one before.
    Right behind that packet it may do so all the same, as Windows does while it is not through with the drop,
  - nobody names a socket to it that is closed already, whose number the next one may have,
  - no port is closed before the sockets that are registered there,
  - nobody waits though there is something to read, or the socket is closed, and no packet comes,
  - and nobody asks AFD for ever: neither since the thread is over that the system tells of the socket, nor since one that goes on keeps
    it though nobody waits there, nor since the system refused it once.

  pion_aio_notes_model.py                 all setups, and each rule left out in turn, which has to be found (a minute)
  pion_aio_notes_model.py <setup> [rule]  one of them, with the shortest way there
"""
import sys, time

# threads, and sockets one after the other
SETUPS = {'two': (2, 2), 'more': (2, 3), 'three': (3, 2)}
# without one of these the model has to find something wrong, with two threads and two sockets
RULES = {
    'first':   '`socket_end` takes the socket from its home before it closes it',
    'open':    'who waits no more is taken from `wants`',
    'behind':  'a task looks whether the socket is closed once it is on the list',
    'end':     'a close puts a packet to the home',
    'dropped': 'what is dropped nobody asks for before the packet that says so',
    'old':     'nor does any other packet end that',
    'whose':   'a packet says whose it is, and one for the socket that the slot had before counts for nothing',
    'again':   'behind that packet it is asked for again if somebody waits',
    'untold':  'with nothing to drop there is no packet, so the home is gone at once',
    'taken':   'the packet of a thread that is over is taken by the next one',
    'over':    'the next one goes by whether the thread of the home is over',
    'port':    'a port is closed with the last socket whose home it was',
    'rests':   'once nobody waits at the home any more it may be asked anew to let go of the socket',
    'nowhere': 'a socket that was refused gets a home again',
    'anew':    'and the waits until then are counted from the refusal on',
    'off':     'who waited where it was refused is taken off the list before another thread may be its home',
    'awake':   'the call that tells of a socket whose note has just gone does not wait, so a refusal is seen at once',
}
AWAY = 2 # `AWAY_FOR`
DROPPED = 2 # `armed`
NOWHERE = -1 # `g_nowhere`
LATE = (NOWHERE, 'late') # `reg`: the packet that says that the note is gone was taken, but the system is not through with the drop
class Bad(Exception): pass

class Model:
    # sock: (nth, ready, closing, pins, reg)   reg: None, (port, 'armed' | 'idle' | 'dropped') or LATE
    # slot: (home, armed, elsewhere)           elsewhere: up to AWAY, + 1: was asked, -1: not before somebody waits there anew
    # thread: (at, waits, wanted, queue, over, uses, port_open)
    #   wanted: which socket was put there, or None
    def __init__(self, threads, sockets, off=()): self.threads, self.sockets, self.off = threads, sockets, off
    def start(self):
        return ((0, 0, 0, 0, None), (None, 0, 0)) + (((), 0, None, (), 0, 1, 1),) * self.threads

    def register(self, sock, me, nth, T):
        """The socket, a packet if there is something already, and whether it was refused."""
        if sock[0] != nth or sock[3] == 0 and sock[2]: raise Bad('asks for a socket that is closed')
        reg = sock[4]
        if reg == LATE: return sock, None, 1
        if reg and (reg[0] != me or reg[1] == 'dropped'): raise Bad('is refused: %s of %d is %s' % ('the port', reg[0], reg[1]))
        if sock[1]: return sock[:4] + ((me, 'idle'),), ('in', nth), 0
        return sock[:4] + ((me, 'armed'),), None, 0
    def drop(self, sock, port, T):
        """Whether there was something, and the packet lies there."""
        reg = sock[4]
        if not reg or reg[0] != port or reg[1] == 'dropped': return sock, T, 0
        t = list(T[port])
        t[3] = t[3] + (('gone', sock[0]),)
        T = T[:port] + (tuple(t),) + T[port + 1:]
        return sock[:4] + ((port, 'dropped'),), T, 1
    @staticmethod
    def take(sock, port, packets):
        if ('gone', sock[0]) in packets and sock[4] and sock[4] == (port, 'dropped'): return sock[:4] + (LATE,)
        return sock
    def let_go(self, sock, T, h):
        """`home_drop`"""
        t = list(T[h])
        t[5] -= 1
        if not t[5] or ('port' in self.off and t[4]):
            t[6] = 0
            if sock[4] and sock[4][0] == h: raise Bad('closes the port of %d, where the socket is registered' % h)
        return T[:h] + (tuple(t),) + T[h + 1:]

    def next(self, st):
        sock, slot = st[:2]
        T = st[2:]
        nth, ready, closing, pins, reg = sock
        is_open = nth < self.sockets
        if slot[0] == NOWHERE:
            if is_open and not closing and not 0 <= slot[2] < AWAY: raise Bad('all ask AFD, and will for ever: the socket gets no home any more')
        elif is_open and not closing and slot[0] is not None and slot[1] != DROPPED and not 0 <= slot[2] <= AWAY:
            at, waits, _, queue, over = T[slot[0]][:5]
            if not over and not at and not waits and not any(x in (('leave', nth), ('gone', nth)) for x in queue): raise Bad('nobody waits at the home, thread %d, and nobody asks it to let go' % slot[0])
        def out(sock, slot, T): return (sock, slot) + T
        def closed(T): # what still lies there for the socket that is closed now changes nothing, once a packet says whose it is
            if 'whose' in self.off: return T
            return tuple((tuple(x for x in t[0] if x[0] != 'came' or x[1][1] != nth),) + t[1:3] + (tuple(x for x in t[3] if x[1] != nth),) + t[4:] for t in T)
        def put(T, me, **to):
            t = list(T[me])
            for k, v in to.items(): t[('at', 'waits', 'wanted', 'queue', 'over', 'uses', 'port').index(k)] = v
            return T[:me] + (tuple(t),) + T[me + 1:]
        if is_open and not ready and not (closing and not pins):
            r, U = reg, T
            if reg and reg[1] == 'armed': r, U = (reg[0], 'idle'), put(T, reg[0], queue=T[reg[0]][3] + (('in', nth),))
            yield 'system', 'something comes', out((nth, 1, closing, pins, r), slot, U)
        if reg == LATE: yield 'system', 'is through with the drop', out((nth, ready, closing, pins, None), slot, T)
        for me in range(self.threads):
            at, waits, wanted, queue, over, uses, port = T[me]
            if over: continue
            home, armed, away = slot
            act = at[0] if at else ('top',)
            rest = at[1:]
            go = lambda *steps: tuple(steps) + rest
            unpinned = lambda sock: (sock[:3] + (sock[3] - 1, sock[4]), sock[2] and sock[3] == 1) # whether it was the last one of a closed socket
            if act[0] == 'top':
                if is_open and not closing and not waits: # a task waits: it has the socket
                    if home == me:
                        U = put(T, me, waits=1, wanted=nth if armed == 0 or (armed == DROPPED and 'dropped' in self.off) else wanted, at=go(('look',)))
                        s = (nth, ready, closing, pins + 1, reg)
                        if 'behind' in self.off: U = put(U, me, at=()) # it looked before
                        yield me, 'waits at home', out(s, (home, armed, 0), U)
                    else: yield me, 'waits, not its home', out((nth, ready, closing, pins + 1, reg), slot, put(T, me, at=go(('here',))))
                if waits: # a limit or a cancel
                    s, last = unpinned(sock)
                    keeps = away if home != me or 'rests' in self.off else max(away, 0)
                    yield me, 'goes on early', out(s, (home, armed, keeps), put(T, me, waits=0, wanted=wanted if 'open' in self.off else None, at=go(('destroy',)) if last else ()))
                if is_open and not closing: yield me, 'closes', out((nth, ready, 1, pins + 1, reg), slot, put(T, me, at=go(('closed',))))
                # it asks the system
                if wanted is not None or queue:
                    s, q, a, first = sock, queue, armed, ()
                    if wanted is not None:
                        s, packet, refused = self.register(sock, me, wanted, T)
                        if packet: q = q + (packet,)
                        if refused: first = ('refused',),
                        else: a = 1
                        if refused and not q and 'awake' in self.off:
                            yield me, 'asks, is refused, and that call waits', out(s, slot, put(T, me, wanted=None, at=(('waits',),)))
                            continue
                    for n in {len(q), min(1, len(q))}:
                        yield me, 'asks, and takes %s' % (', '.join(x[0] for x in q[:n]) or 'nothing'), out(self.take(s, me, q[:n]), (home, a, away), put(T, me, wanted=None, queue=q[n:], at=first + tuple([('came', x) for x in q[:n]])))
                elif waits:
                    if ready: raise Bad('%d waits, though there is something, and no packet comes' % me)
                    if closing and not any(x[:1] == ('closed',) for t in T for x in t[0]): raise Bad('%d waits for a socket that is closed, and no packet comes' % me)
                if not waits: # its group is over
                    U = put(T, me, over=1, wanted=None)
                    yield me, 'is over', out(sock, slot, self.let_go(sock, U, me))
            elif act[0] == 'look':
                if closing:
                    s, last = unpinned(sock)
                    yield me, 'sees that it is closed', out(s, slot, put(T, me, waits=0, wanted=None, at=go(('destroy',)) if last else rest))
                else: yield me, 'sleeps', out(sock, slot, put(T, me, at=rest))
            elif act[0] == 'here': # `home_here`
                s, U, here, left = sock, T, home is None, None
                if home not in (None, NOWHERE) and T[home][4] and 'over' not in self.off:
                    s, U, was = self.drop(sock, home, T)
                    if 'taken' not in self.off: s, U = self.take(s, home, U[home][3]), put(U, home, queue=())
                    here, left = 1, home
                elif home is not None:
                    if away >= 0: away = min(away + 1, AWAY + 1)
                    if away == AWAY and home == NOWHERE: here = 'nowhere' not in self.off
                    elif away == AWAY and ('leave', nth) not in T[home][3]: U = put(T, home, queue=T[home][3] + (('leave', nth),)) # a second one says nothing new
                if here:
                    U = put(U, me, uses=U[me][5] + 1, waits=1, wanted=nth, at=go(('look',)))
                    if left is not None: U = self.let_go(s, U, left)
                    if 'behind' in self.off: U = put(U, me, at=())
                    yield me, 'becomes its home', out(s, (me, 0, 0), U)
                else: # AFD
                    if home != NOWHERE and T[home][4]: raise Bad('%d asks AFD, and will for ever: the thread of the home is over' % me)
                    s, last = unpinned(sock)
                    yield me, 'asks AFD', out(s, (home, armed, away), put(U, me, at=go(('destroy',)) if last else rest))
            elif act[0] == 'closed': # `asks_end`
                U = T
                if pins > 1 and home not in (None, NOWHERE) and 'end' not in self.off: U = put(T, home, queue=T[home][3] + (('end', nth),))
                s, last = unpinned(sock)
                yield me, 'has told so' if pins > 1 else 'is alone with it', out(s, slot, put(U, me, at=go(('destroy',)) if last else rest))
            elif act[0] == 'destroy': # `socket_end`
                if 'first' in self.off: yield me, 'closes the socket', out((nth + 1, 0, 0, 0, None), slot, closed(put(T, me, at=go(('left', home, 1)))))
                else: yield me, 'takes it from its home', out(sock, (None, 0, 0), put(T, me, at=go(('ends', home))))
            elif act[0] == 'ends': yield me, 'closes the socket', out((nth + 1, 0, 0, 0, None), slot, closed(put(T, me, at=go(('left', act[1], 0)))))
            elif act[0] == 'left':
                U = put(T, me, at=rest)
                if act[1] not in (None, NOWHERE): U = self.let_go(sock, U, act[1])
                yield me, 'lets go of that home', out(sock, (None, 0, 0) if act[2] else slot, U)
            elif act[0] == 'refused' and 'off' in self.off: yield me, 'has no home for it any more', out(sock, (NOWHERE, 0, 0), put(T, me, at=go(('tells',))))
            elif act[0] == 'tells':
                if home not in (None, NOWHERE) and T[home][1]: raise Bad('%d tells those who wait at %d, too' % (me, home))
                s, last = unpinned(sock)
                yield me, 'tells who waited, and asks AFD', out(s, slot, self.let_go(s, put(T, me, waits=0, at=go(('destroy',)) if last else rest), me))
            elif act[0] == 'refused': # `notes_passed`
                s, last = unpinned(sock)
                U = self.let_go(s, put(T, me, waits=0, at=go(('destroy',)) if last else rest), me)
                yield me, 'was refused, and asks AFD', out(s, (NOWHERE, 0, max(away, 0) if 'anew' in self.off else 0), U)
            elif act[0] == 'waits':
                if queue: yield me, 'hears of it with a packet', out(sock, slot, put(T, me, queue=(), at=(('refused',),) + tuple(('came', x) for x in queue)))
                elif ready or closing: raise Bad('%d waits in the call that refused the socket, though there is something, or it is closed' % me)
            elif act[0] == 'came': # `note_came`
                (p, whose), s, U, goes = act[1], sock, T, 0
                if home == me and (whose == nth or 'whose' in self.off):
                    dropped = armed == DROPPED
                    if p == 'leave':
                        if not dropped and not waits:
                            if any(x[0] == 'left' and x[2] for t in T for x in t[0]): raise Bad('drops the note of a socket that is closed')
                            s, U, was = self.drop(sock, me, T)
                            armed, goes = DROPPED if was or 'untold' in self.off else 0, not was and 'untold' not in self.off
                    elif not dropped or p == 'gone' or 'old' in self.off:
                        goes = p == 'gone' and dropped and not waits
                        armed = 0
                    if p in ('gone', 'leave'): away = -1
                    told = waits and p in ('in', 'end')
                    if told and 'rests' not in self.off: away = max(away, 0)
                    last = 0
                    if told:
                        s, last = unpinned(s)
                        if s[1]: s = s[:1] + (0,) + s[2:] # it reads that
                    w = 0 if told else waits
                    want = U[me][2] if w else None
                    if w and armed == 0 and not (p == 'gone' and 'again' in self.off): want = nth
                    U = put(U, me, waits=w, wanted=want, at=go(('destroy',)) if last else rest)
                    if goes: U = self.let_go(s, U, me)
                    yield me, 'has the packet "%s"' % p, out(s, (None if goes else me, 0 if goes else armed, away), U)
                else: yield me, 'has "%s" of a socket that is not its own' % p, out(sock, slot, put(T, me, at=rest))

def run(setup, off=(), show=False):
    """What is wrong, or None. With `show` the way there too."""
    m, t = Model(*SETUPS[setup], off), time.time()
    first = m.start()
    seen, line, wrong = {first: None}, [first], None
    while line and not wrong:
        new = []
        for st in line:
            try:
                for who, what, to in m.next(st):
                    if to not in seen:
                        seen[to] = (st, who, what)
                        new.append(to)
            except Bad as e:
                wrong = str(e)
                break
        line = new
    way = []
    while wrong and seen[st]: way.append(seen[st][1:]); st = seen[st][0]
    print(f'{setup:5} {"without " + off[0] if off else "as it is":15} {len(seen):8} states {time.time() - t:5.1f} s  ' + (f'wrong after {len(way)} steps: {wrong}' if wrong else 'holds'), flush=True)
    if show:
        for who, what in way[::-1]: print(f'    {who if who == "system" else f"thread {who}"} {what}')
    return wrong

if __name__ == '__main__':
    import multiprocessing as mp, resource
    if sys.platform == 'linux': resource.setrlimit(resource.RLIMIT_AS, (3 << 30,) * 2) # a Mac refuses it
    a = sys.argv[1:]
    if a: sys.exit(bool(run(a[0], tuple(a[1:2]), True)))
    jobs = [('three', ()), ('more', ()), ('two', ())] + [('two', (r,)) for r in RULES]
    with mp.get_context('fork').Pool(min(4, mp.cpu_count()), maxtasksperchild=1) as p: r = p.starmap(run, jobs, chunksize=1)
    fail = [f'{s} {"without " + off[0] if off else "as it is"}' for (s, off), wrong in zip(jobs, r) if bool(wrong) != bool(off)]
    print('NOT AS IT HAS TO BE: ' + ', '.join(fail) if fail else 'all as it has to be')
    sys.exit(bool(fail))
