# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# forksee.py LASTLOG: watches from outside (reads /proc only) every a64run that runs "drop .. forkbusy" and is not a child of one: descriptors, threads, mappings, private KiB.
# One line per run: first sample with its threads, highest, last sample. Ends when LASTLOG has its end line, or after 90 minutes. CPUs 5,13.
import os, re, sys, time
def rd(p):
    try:
        with open(p, 'rb') as f: return f.read()
    except OSError: return b''
def busy(pid):
    a = rd(f'/proc/{pid}/cmdline').split(b'\0')
    return os.path.basename(a[0]) == b'a64run' and any(re.fullmatch(rb'(fork|swap|onlyfork|held|fill|open|many)busy\d*', x) for x in a)
def sample(pid):
    try: fds = len(os.listdir(f'/proc/{pid}/fd'))
    except OSError: return None
    st, maps = rd(f'/proc/{pid}/status').decode(), rd(f'/proc/{pid}/maps').count(b'\n')
    t = re.search(r'Threads:\s+(\d+)', st); m = re.search(r'RssAnon:\s+(\d+)', st)
    return (fds, int(t[1]), maps, int(m[1])) if t and m and maps else None
end = time.time() + 5400
seen, rd_args = set(), {}
while time.time() < end and b'\nend 20' not in rd(sys.argv[1]):
    for pid in [p for p in os.listdir('/proc') if p.isdigit() and p not in seen]:
        if not busy(pid): continue
        seen.add(pid)
        rd_args[pid] = [x for x in rd(f'/proc/{pid}/cmdline').split(b'\0')[1:] if x in (b'-X', b'-A', b'-B') or b'busy' in x]
        m = re.search(r'PPid:\s+(\d+)', rd(f'/proc/{pid}/status').decode())
        if not m or busy(m[1]): continue
        all_ = []
        while (s := sample(pid)):
            all_.append(s); time.sleep(0.02 if len(all_) > 3000 else 0.01)
        at = [s for s in all_ if s[1] >= 5]
        if at:
            print(time.strftime('%T', time.gmtime()), 'pid', pid, 'samples', len(at), '(fds, threads, mappings, private KiB): first', at[0], 'highest', tuple(max(c) for c in zip(*at)), 'last', at[-1], 'private KiB at each eighth', [at[(len(at) - 1) * i // 8][3] for i in range(9)], 'mappings at each eighth', [at[(len(at) - 1) * i // 8][2] for i in range(9)],
                'second half: private highest', max(s[3] for s in at[len(at) // 2:]), 'against its first', at[len(at) // 2][3], ' '.join(x.decode() for x in rd_args.get(pid, [])), flush=True)
        else:
            print('pid', pid, 'too short to see', len(all_), flush=True)
    time.sleep(0.05)
print('forksee end', flush=True)
