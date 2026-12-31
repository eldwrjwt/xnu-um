# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# memlog.py A64RUN NAME LOG [NAME LOG ...]: reads what memlog.c wrote; private memory in KiB by kind, at the peak and at the end, one column for each log.
# Mapping rows are exact page counts. Heap rows are live bytes (with malloc's 8 bytes each) by the function that asked for them; "heap, rest" is the
# difference to the heap's pages: free pieces, malloc's own, less what was asked for and never touched.
import re, subprocess, sys
exe, a = sys.argv[1], sys.argv[2:]
HEAD = re.compile(r'^([0-9a-f]+)-([0-9a-f]+) (\S+) (\S+) (\S+) (\d+) *(.*)$')
names = {}

def where(addrs, base):
    want = sorted({x - base for x in addrs if x - base not in names and 0 < x - base < 1 << 28})
    if want:
        out = subprocess.run(['addr2line', '-afiCe', exe] + [hex(x - 1) for x in want], capture_output=True, text=True).stdout.split('\n')
        cur, got = None, {}
        for l in out:
            if re.fullmatch(r'0x[0-9a-f]+', l): cur = int(l, 16) + 1; got[cur] = []
            elif cur is not None and l: got[cur].append(l)
        for k, v in got.items():
            f = v[0::2]
            names[k] = re.sub(r'\(.*', '', f[-1].replace('Dynarmic::Backend::X64::', '').replace('(anonymous namespace)::', ''))[:70] if f else '?'
        assert len(got) == len(want), 'addr2line'

def snap(text):
    rows, kinds, pages = [], {}, []
    live, maps, m = [], [], None
    for l in text.split('\n'):
        h = HEAD.match(l)
        if h: m = [int(h[1], 16), int(h[2], 16), h[3], h[7], 0, 0]; rows.append(m)
        elif l.startswith('Anonymous:'): m[4] = int(l.split()[1])
        elif l.startswith('Pss_Dirty') or l.startswith('KernelPageSize'): pass
        elif l.startswith('L '): p, s, u, w = l.split()[1:]; live.append((int(p, 16), int(s), int(u) + 8, int(w, 16)))
        elif l.startswith('M '): maps.append([int(x, 16) for x in l.split()[1:]])
        elif l.startswith('P '): pages.append(l.split()[2:])
    base = min(r[0] for r in rows if r[3] == exe); own = [(r[0], r[1]) for r in rows if r[3] == exe]
    inexe = lambda x: any(lo <= x < hi for lo, hi in own)
    where([x[3] for x in live if inexe(x[3])] + [x[2] for x in maps if inexe(x[2])], base)
    who = lambda x: names.get(x - base, '?') if inexe(x) else 'a library'
    def add(k, v): kinds[k] = kinds.get(k, 0) + v
    for r in rows:
        if not r[4]: continue
        mine = [x for x in live if r[0] <= x[0] < r[1]]
        from_map = [x for x in maps if x[0] < r[1] and x[0] + x[1] > r[0]]
        if r[3] == '[heap]' or (mine and not from_map and r[3] == ''):
            big = r[3] == '' and len(mine) == 1 and mine[0][2] * 1.2 + 65536 > r[1] - r[0]
            if big: add('own mapping of malloc: %s' % who(mine[0][3]), r[4]); continue
            for x in mine: add('heap: %s' % who(x[3]), x[2] / 1024)
            add('heap, rest', r[4] - sum(x[2] for x in mine) / 1024)
        elif not r[3] and r[0] % (64 << 20) == 0 and r[1] - r[0] < 64 << 20 and not from_map: add('heap, rest', r[4])     # a thread's part of malloc's memory, nothing live in it
        elif r[3]: add('mapping: %s %s' % (r[3].split('/')[-1], 'stack' if r[3] == '[stack]' else r[2]), r[4])
        elif r[2] == 'rwxp': add('code memory', r[4])
        elif from_map: add('mapping made by %s' % who(from_map[-1][2]), r[4])
        else: add('mapping, maker not seen, %d KiB %s' % ((r[1] - r[0]) // 1024, r[2]), r[4])
    return kinds, sum(r[4] for r in rows), ' '.join('%s-%s' % tuple(p) for p in pages), len(live)

logs = []
for name, f in zip(a[0::2], a[1::2]):
    t = open(f).read(); assert t.endswith('DONE\n'), f
    head, peak, end = re.match(r'(TOTAL.*?\n)(SNAP.*?)(SNAP end.*)$', t, re.S).groups()
    assert ' dropped 0\n' in head, head
    print(name, head.strip()); print('   ', peak.split('\n')[0]); print('   ', end.split('\n')[0]); logs.append((name, snap(peak), snap(end)))
for i, what in ((1, 'PEAK'), (2, 'END')):
    print('%s%s   KiB' % (what, ''.join('%12s' % l[0] for l in logs)))
    keys = sorted({k for l in logs for k in l[i][0]}, key=lambda k: -abs(logs[-1][i][0].get(k, 0) - logs[0][i][0].get(k, 0)))
    small = [0.0] * len(logs)
    for k in keys:
        v = [l[i][0].get(k, 0) for l in logs]
        if max(v) < 2 and max(v) - min(v) < 0.5: small = [x + y for x, y in zip(small, v)]; continue
        print('%s %+9.1f  %s' % (''.join('%12.1f' % x for x in v), v[-1] - v[0], k))
    print('%s %+9.1f  all rows under 2 KiB' % (''.join('%12.1f' % x for x in small), small[-1] - small[0]))
    tot = [sum(l[i][0].values()) for l in logs]
    print('%s %+9.1f  SUM (pages counted: %s)' % (''.join('%12.1f' % x for x in tot), tot[-1] - tot[0], ' '.join(str(l[i][1]) for l in logs)))
    for l in logs: assert abs(sum(l[i][0].values()) - l[i][1]) < 0.01; print('    code memory, pages there, %s: %s' % (l[0], l[i][2]))
