# table.py RAW..: one raw file of each machine. For each film and number of processors: pictures a second and processor time
# for each picture, by one thread and by the rule; the ratio of a machine is the median of its rounds.
import collections, json, statistics as st, sys
cells, machines = collections.defaultdict(dict), []
for at in sys.argv[1:]:
    rows = [json.loads(x) for x in open(at)]
    machines.append(next(r for r in rows if r['what'] == 'machine')['cpu'])
    for key in dict.fromkeys((r['what'], r['film'], r['cores']) for r in rows if r['what'] in ('long', 'short')):
        mine = [r for r in rows if (r['what'], r.get('film'), r.get('cores')) == key]
        if key[0] == 'short':
            for i, r in enumerate(mine):
                r['round'] = i // 4
        rounds = collections.defaultdict(lambda: {0: [], 1: []})
        for r in mine:
            rounds[r['round']][r['one']].append(r)
        rate = lambda rs: 1e3 * sum(r['n'] for r in rs) / sum(r['ms'] for r in rs)
        cost = lambda rs: sum(r['cpu'] for r in rs) / sum(r['n'] for r in rs)
        whole = {k: [r for r in mine if r['one'] == k] for k in (0, 1)}
        by = [sum(r['by'][i] for r in whole[0]) for i in range(4)]
        cells[key][at] = dict(
            kept=st.median(rate(v[0]) / rate(v[1]) for v in rounds.values()), more=st.median(cost(v[0]) / cost(v[1]) for v in rounds.values()),
            each=[rate(v[0]) / rate(v[1]) for v in rounds.values()], one=(rate(whole[1]), cost(whole[1])), rule=(rate(whole[0]), cost(whole[0])),
            others=st.mean(r['others'] for r in mine), steal=st.mean(r['steal'] for r in mine), alone=by[0] / sum(by) if sum(by) else 1)
print(len(machines), 'machines:', ', '.join(f'{n} x {m}' for m, n in collections.Counter(machines).most_common()))
print('\n| | film | processors of the rule | pictures/s, one thread -> rule | kept: median (worst) | processor ms a picture | more: median (worst) | by one thread | others |')
print('| --- | --- | --- | --- | --- | --- | --- | --- | --- |')
for (what, film, cores), per in cells.items():
    v = list(per.values()); mid = lambda f: st.median(f(x) for x in v)
    print(f"| {what} | {film} | {cores or 'its own'} | {mid(lambda x: x['one'][0]):.1f} -> {mid(lambda x: x['rule'][0]):.1f} | "
          f"{100 * mid(lambda x: x['kept']):.1f} % ({100 * min(x['kept'] for x in v):.1f} %) | {mid(lambda x: x['one'][1]):.1f} -> {mid(lambda x: x['rule'][1]):.1f} | "
          f"{100 * mid(lambda x: x['more']) - 100:+.1f} % ({100 * max(x['more'] for x in v) - 100:+.1f} %) | {100 * mid(lambda x: x['alone']):.1f} % | {mid(lambda x: x['others']):.2f} |")
print()
for key, per in cells.items():
    print(key, 'kept by machine:', ' '.join(f"{100 * x['kept']:.1f}" for x in per.values()), '| more:', ' '.join(f"{100 * x['more'] - 100:+.1f}" for x in per.values()),
          '| rounds spread:', f"{100 * st.mean(st.pstdev(x['each']) for x in per.values()):.1f} %", '| steal:', f"{max(x['steal'] for x in per.values()):.2f}")
