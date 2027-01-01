#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""framedone.py [--events] FILE: WindowServer's frame events as a table of frames.

FILE: the output of `sysctl -n machdep.um.framedone_log` in the guest (boot switch um_framedone), or a log that holds
those lines. A frame is what one thread does between the start and the end of Updater_Overall. Printed per frame: when it
started, and after how many ms each step came; "vbl" is the age of the last vblank at the start and "+N" the number of
vblanks that passed until the end. Then the spread of each step over all frames. --events: all events, one per line.
Times are the host's CLOCK_MONOTONIC, as in the lines of the host side of the display."""
import argparse
import re
import sys

NAMES = {0x31d000a4: 'overall', 0x31d00050: 'encode', 0x31d0000c: 'render', 0x31d00010: 'complete',
         0x31d000a0: 'present', 0x31d0009c: 'present_empty'}
FUNC = {0: '', 1: '<', 2: '>', 3: '?'}
OVERALL = 0x31d000a4
LINE = re.compile(r'\b([0-9a-f]{16}) ([0-9a-f]{16}) ([0-9a-f]{8}) ([0-9a-f]{8}) ([0-9a-f]{6}) ([0-9a-f]{5})\s*$')


def name(code):
    return NAMES.get(code & ~3, f'{code & ~3:08x}') + FUNC[code & 3]


def read(path):
    seen = {}
    with open(path, errors='replace') as f:
        for line in f:
            m = LINE.search(line)
            if m:
                ev = tuple(int(x, 16) for x in m.groups())
                if ev[3] != 0:
                    seen[ev] = None     # a file with two readings of the log holds most events twice
    return sorted(seen)


def frames(events):
    """-> [(first event, last event, [(name, ms)])] of the whole frames, and the number of events outside of frames"""
    running, done, outside = {}, [], 0
    for ev in events:
        ns, _, _, code, tid, _ = ev
        if code == OVERALL | 1:
            if tid in running:
                outside += len(running[tid])    # no end: its start was the last thing seen
            running[tid] = [ev]
        elif tid not in running:
            outside += 1
        else:
            running[tid].append(ev)
            if code == OVERALL | 2:
                evs = running.pop(tid)
                done.append((evs[0], ev, [(name(e[3]), (e[0] - evs[0][0]) / 1e6) for e in evs[1:]]))
    return done, outside + sum(len(v) for v in running.values())


def spread(values):
    v = sorted(values)
    return f'n {len(v)} min {v[0]:.2f} median {v[len(v) // 2]:.2f} p95 {v[int(len(v) * 0.95)]:.2f} max {v[-1]:.2f}'


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--events', action='store_true', help='print every event')
    ap.add_argument('file')
    a = ap.parse_args()
    events = read(a.file)
    if not events:
        sys.exit('no events')
    if a.events:
        for ns, vns, vbl, code, tid, pid in events:
            print(f'{ns / 1e6:.3f} pid {pid} tid {tid} {name(code)} vblank {vbl} age {(ns - vns) / 1e6:.2f}')
        return
    done, outside = frames(events)
    steps = {}
    for first, last, evs in done:
        print(f'{first[0] / 1e6:.3f} tid {first[4]} vbl {(first[0] - first[1]) / 1e6:.2f} '
              f'+{(last[2] - first[2]) & 0xffffffff}  ' + ' '.join(f'{n} {ms:.2f}' for n, ms in evs))
        for n, ms in evs:
            steps.setdefault(n, []).append(ms)
    print(f'{len(events)} events, {len(done)} whole frames, {outside} events outside of them')
    for n, v in steps.items():
        print(f'{n}: {spread(v)} ms after the start')


if __name__ == '__main__':
    main()
