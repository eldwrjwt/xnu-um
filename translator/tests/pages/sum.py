# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# sum.py DIR: medians of time-in.sh's rounds, their spread, and the ratios. rc 1 when two forms computed different results.
import collections, glob, math, re, statistics, sys
t, res, bad = collections.defaultdict(list), {}, 0
forms = ['native', 'today', 'pdirect', 'table']
for f in forms:
    for n in sorted(glob.glob(f'{sys.argv[1]}/{f}.*')):
        if n.endswith('.err'):
            continue
        for line in open(n):
            k, ns, r = line.split()
            t[k, f].append(int(ns))
            bad |= res.setdefault(k, r) != r
names = list(dict.fromkeys(k for k, _ in t))
m = {k: statistics.median(v) for k, v in t.items()}
print('%-11s' % 'loop' + ''.join('%10s' % f for f in forms) + '   ms   today/native table/native table/today pdirect/today  spread of today, table (max-min)/median')
g = collections.defaultdict(list)
for k in names:
    q = [m[k, 'today'] / m[k, 'native'], m[k, 'table'] / m[k, 'native'], m[k, 'table'] / m[k, 'today'], m[k, 'pdirect'] / m[k, 'today']]
    for i, v in enumerate(q):
        g[i].append(v)
    s = [(max(t[k, f]) - min(t[k, f])) / m[k, f] for f in ('today', 'table')]
    print('%-11s' % k + ''.join('%10.1f' % (m[k, f] / 1e6) for f in forms) + '     ' + ''.join('%13.2f' % v for v in q) + '  ' + ' '.join('%5.1f%%' % (100 * v) for v in s))
print('geometric mean' + ' ' * 42 + ''.join('%13.2f' % math.exp(statistics.fmean(map(math.log, g[i]))) for i in range(4)))
w = collections.defaultdict(list)
for n in glob.glob(f'{sys.argv[1]}/whole.*'):
    for line in open(n):
        p, f, ns = line.split()
        w[p, f].append(int(ns))
for p in dict.fromkeys(p for p, _ in w):
    a, b = (statistics.median(w[p, f]) for f in ('direct', 'table'))
    print(f'{p}, whole run: today {a / 1e6:.1f} ms, table {b / 1e6:.1f} ms, table/today {b / a:.2f}')
for f in ('today', 'table'):
    for line in open(f'{sys.argv[1]}/{f}.1.err'):
        if re.match('blocks', line):
            print(f'{f}: {line.strip()}')
print('results', 'DIFFER' if bad else 'the same in all forms')
sys.exit(bad)
