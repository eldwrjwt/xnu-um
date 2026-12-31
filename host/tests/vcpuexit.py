# SPDX-License-Identifier: BSD-2-Clause-Patent
# vcpuexit.py LOG...: dead-vCPU check for xnu-um boot logs (standard check for every timed boot, 2026-12-26).
#
# Reads the host's exit lines "xnu-um: vCPU N: X irq batches, ..., K kfaults; kick signals S sent" and flags a boot
# where one vCPU took < 10% of the irq batches of the reference vCPU: the busiest vCPU other than vCPU 0 when the
# boot has 3+ vCPUs (vCPU 0 also takes the device interrupts), else vCPU 0. Over 1321 boot logs (2026-12-23..26) the
# ratio has a gap between 10% and 15%: the 22 boots below it are boots where one vCPU stopped taking work (all but
# three already from the start of boot: kfaults 0-18 against 100-900 for a working vCPU). See docs/known-issues.md.
#
# Output per log: "OK" or "DEAD-VCPU", the ratio, and v<N>:<irq batches>/<kfaults>/<kick signals> for each vCPU.
# A log without 2+ vCPU exit lines prints "NO-EXIT-LINES" (1-vCPU boot, or the host did not reach its exit).
# In-process mode (um_inproc=1) serves guest timers on vCPU 0. The timer probe tlat ("@@TL <phase> <class> n <N> ..." lines)
# then adds one vCPU 0 interrupt per wake-up, which made two healthy vCPUs look starved (cm-fast-l1, 2026-12-27: 540560 of
# vCPU 0's 612107). Those wake-ups are taken off vCPU 0 for the all-starved rule only, in-process logs only; the output
# says so ("probe N"). The comparison of the other vCPUs with each other is unchanged.
#
# Fast-mode rule (in-process logs whose host prints "xnu-um: vCPU N: last kick sent X us before the end, last taken Y us
# before the end[; one is still on its way]", 2026-12-27). Irq batches do not measure work there: vCPU 0 takes every
# guest timer, so the app vCPUs take 2-6% of its batches while they work (kf132-b0/b20: vCPU 1 and 2 took kicks until
# 0.4-3.5 s before the end of a 420 s boot, yet the all-starved ratio was 0.030), and a lightly loaded 4-vCPU boot puts
# one vCPU under 10% of another (ho3a: vCPU 3 took kicks until 4.6 s before the end). So the verdict there is by
# last activity instead, per vCPU: DEAD if it never took a kick (taken -1), if it took none in the last
# max(60 s, 25% of the boot) (boot length = the last memlog second), if a kick sent more than 5 s before the end is
# still on its way (lost), or if a vCPU with an exit line has no kick line while the others do (never kicked). Over 174
# in-process logs with the line (2026-12-27), the largest last-taken age of any vCPU was 20 s. The irq-batch ratio is
# still printed, as a hint ("ratio hint"). Ring-mode logs, and in-process logs without the line, keep the rules above.
#
# Exit status: 1 if any log is DEAD-VCPU, else 0. A flagged timed boot is reported separately and rerun.
# Logs are untrusted data: bounded line reads, regex parsing only. Run with python3 -I.
import sys, re
pat = re.compile(r'xnu-um: vCPU (\d+): (\d+) irq batches, \d+ deferred kicks, \d+ preemptions, (\d+) kfaults; '
                 r'kick signals (\d+) sent')
tl = re.compile(r'@@TL \S+ (?:def|ui) +n (\d{1,9}) ')
lk = re.compile(r'xnu-um: vCPU (\d+): last kick sent (\d{1,15}) us before the end, last taken (-1|\d{1,15}) us before '
                r'the end(; one is still on its way)?')
ml = re.compile(r'memlog (\d{1,9}) s:')
THRESH = 0.10
FAST_MIN_S, FAST_FRAC, LOST_S = 60.0, 0.25, 5.0
bad = 0
for p in sys.argv[1:]:
    v = {}
    last = {}                       # vCPU -> (sent age s, taken age s or None, pending)
    inproc = False
    probe = 0
    mem_s = 0
    try:
        with open(p, 'rb') as f:
            for k, raw in enumerate(f):
                if k > 2000000:
                    break
                if not inproc and b'boot-args' in raw and b'um_inproc=1' in raw:
                    inproc = True
                if b'@@TL ' in raw:
                    m = tl.search(raw[:600].decode('latin-1'))
                    if m:
                        probe += int(m.group(1))
                if b'memlog ' in raw:
                    m = ml.search(raw[:200].decode('latin-1'))
                    if m:
                        mem_s = int(m.group(1))
                if b'xnu-um: vCPU' not in raw:
                    continue
                s = raw[:600].decode('latin-1')
                m = pat.search(s)
                if m:
                    v[int(m.group(1))] = (int(m.group(2)), int(m.group(3)), int(m.group(4)))
                    continue
                m = lk.search(s)
                if m:
                    t = int(m.group(3))
                    last[int(m.group(1))] = (int(m.group(2)) / 1e6, None if t < 0 else t / 1e6, m.group(4) is not None)
    except OSError as e:
        print('%s: unreadable (%s)' % (p, e.strerror))
        continue
    if len(v) < 2:
        print('%s: NO-EXIT-LINES' % p)
        continue
    low = min(v, key=lambda c: v[c][0])
    others = [v[c][0] for c in v if c != low and (c != 0 or len(v) < 3)] or [max(x[0] for x in v.values())]
    ref = max(others)
    r = v[low][0] / ref if ref else 1.0
    stats = ' '.join('v%d:%d/%d/%d' % (c, *v[c]) for c in sorted(v))
    if inproc and last:
        lim = max(FAST_MIN_S, FAST_FRAC * mem_s)
        why = []
        for c in sorted(v):
            if c not in last:
                why.append('vCPU %d never kicked' % c)
                continue
            sent, taken, pend = last[c]
            if taken is None:
                why.append('vCPU %d never took a kick' % c)
            elif taken > lim:
                why.append('vCPU %d took no kick in the last %.0f s' % (c, taken))
            if pend and sent > LOST_S:
                why.append('vCPU %d has a kick on its way for %.0f s' % (c, sent))
        dead = bool(why)
        bad |= dead
        ages = ' '.join('v%d:%s' % (c, '-' if c not in last else 'never' if last[c][1] is None else '%.1fs' % last[c][1])
                        for c in sorted(v))
        print('%s: %s fast mode, last kick taken before the end %s (limit %.0f s)%s; ratio hint vCPU %d at %.3f; %s' % (
              p, 'DEAD-VCPU' if dead else 'OK', ages, lim, ': ' + ', '.join(why) if why else '', low, r, stats))
        continue
    # all application vCPUs starved at once (3+ vCPUs): none of them reaches 10% of vCPU 0
    if not inproc or 0 not in v or probe >= v[0][0]:
        probe = 0                   # ring mode, or more wake-ups than interrupts: no correction
    if len(v) >= 3 and 0 in v and v[0][0]:
        v0, app = v[0][0] - probe, max(v[c][0] for c in v if c != 0)
        if app < THRESH * v0:
            r = min(r, app / v0)
    dead = r < THRESH
    bad |= dead
    print('%s: %s vCPU %d at %.3f of the reference; %s' % (p, 'DEAD-VCPU' if dead else 'OK', low, r,
          stats + (' probe %d' % probe if probe else '')))
sys.exit(1 if bad else 0)
