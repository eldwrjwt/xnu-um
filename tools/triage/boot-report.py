#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""boot-report.py: turn an xnu-um real-macOS boot log into triage tables (Markdown on stdout).

    tools/triage/boot-report.py LOG [--json FILE] [--lines N] [--all-jobs]

Input: the console log of tools/run-macos.sh (or tools/triage/boot.sh), best with the boot-args
`launchd_log_serial=1` (launchd's own log on the console), `um_ufault_log=N` (user traps that become Mach
exceptions, xnu/machine/um/x86_64/um_w_trap.c) and `um_pslog=S` (kernel process list every S seconds, um_pslog.c).
Without launchd_log_serial only boot tasks are visible (launchd's "[System Event]" lines).

Sections:
  1. Milestones and the end of the run (EXIT=, panic, launchd reboot).
  2. Jobs: every launchd job (boot tasks and system services) with pid history, spawns, last status (exit code
     or signal), abnormal exits, crashes, xpcproxy init failures, spawn errors, throttles, last relevant lines.
     Failing jobs first, by severity.
  3. User traps (um_ufault_log), grouped by process + trap + rip, with the first report's frames.
  4. Corpse / crash notifications (pid mapped to its job), sandbox and platform-policy denials (console lines and
     the "--- kernel msgbuf ---" tail the host prints at exit), Missing executable, Bad CPU type, spawn errors.
  5. pslog: process lifetimes from the kernel process list (respawns, processes alive at the end).
Standard library only. Exit status 0.
"""
import argparse
import collections
import json
import re
import sys

# ---------------------------------------------------------------------------------------------------- patterns
# com.apple.xpc.launchd|2026-12-21 22:33:56.326936 (keystore-init) <Error>: exited due to SIGSEGV
# com.apple.xpc.launchd|2026-12-21 22:34:00.090747 (system/com.apple.InstallerProgress [60]) <Notice>: exited ...
# com.apple.xpc.launchd|2026-12-21 23:07:07.116520 <Notice>: boot-args = ...
RX_LD = re.compile(r'^com\.apple\.xpc\.launchd\|(?P<ts>\S+ \S+) (?:\((?P<job>[^()]*(?:\([^()]*\)[^()]*)*)\) )?'
                   r'<(?P<lvl>\w+)>: (?P<msg>.*)$')
RX_JOBPID = re.compile(r'^(?P<name>.*?) \[(?P<pid>\d+)\]$')
# [System Event] [6105659371] [ERROR] [Subsystem: launchd] [Event: keystore-init] exited due to SIGSEGV
RX_SYSEV = re.compile(r'^\[System Event\] \[(\d+)\] \[(\w+)\] \[Subsystem: ([^\]]+)\] \[Event: ([^\]]+)\] (.*)$')
RX_EXIT = re.compile(r'^exited (?:due to|with) (?:exit\((?P<code>-?\d+)\)|(?P<sig>SIG[A-Z0-9]+)(?: \| (?P<sigx>[^,]*))?'
                     r'|abnormal code: (?P<abn>-?\d+)'
                     r'|exit reason \(namespace: (?P<rns>\d+) code: (?P<rcode>0x[0-9a-f]+)\) - (?P<rname>\S+)'
                     r'(?: \| (?P<rdet>.*?))?)(?:, ran for (?P<ms>\d+)ms)?$')
RX_XPEXIT = re.compile(r'^xpcproxy exited due to (\S+)')
RX_SPAWNED = re.compile(r'^(?:xpcproxy )?spawned with pid (\d+)|^Successfully spawned \S+\[(\d+)\]')
RX_INITFAIL = re.compile(r'^initialization failure: \S+: (?P<who>.+?) \[\d+\]\[[0-9A-F-]+\]: (?P<code>0x[0-9a-f]+)')
RX_SPAWNERR = re.compile(r'posix_spawn\((?P<path>[^)]*)\)(?:, error (?P<err>.*)|: (?P<err2>.*))')
RX_MISSING = re.compile(r"Missing executable detected\. Job: '([^']+)'(?: Executable: '([^']*)')?")
RX_BADCPU = re.compile(r'Bad CPU type')
RX_THROTTLE = re.compile(r'^Service only ran for (\d+) seconds')
RX_CRIT = re.compile(r'rebooting due to critical process crashes: (.*)|critical process (\S+)')
# kernel / sandbox: "System Policy: xpcproxy(569) deny(5) file-read-data /dev/null", "Sandbox: proc(12) deny(1) op x"
RX_SBX = re.compile(r'(?P<pol>Sandbox|System Policy): (?P<proc>[^\s()]+(?: [^\s()]+)*)\((?P<pid>\d+)\) '
                    r'(?P<act>deny|allow)\((?P<n>\d+)\) (?P<op>\S+)(?: (?P<tgt>.*?))?'
                    r'(?=System Policy: |Sandbox: |$)')
RX_UFAULT = re.compile(r'xnu-um ufault: pid (?P<pid>-?\d+) (?P<name>.+?) tid (?P<tid>\d+) trap (?P<trap>\d+) '
                       r'addr (?P<addr>0x[0-9a-f]+) rip (?P<rip>0x[0-9a-f]+) err (?P<err>0x[0-9a-f]+) '
                       r'exc (?P<exc>\d+) code (?P<code>0x[0-9a-f]+)')
RX_UFRAME = re.compile(r'xnu-um ufault:\s+frame (0x[0-9a-f]+)')
RX_PSHDR = re.compile(r'xnu-um pslog t=(\d+)s')
RX_PSITEM = re.compile(r' (\d+)/(\d+) (.+?) (\d+)t ([?IRSTZ])(?= \d+/\d+ |$)')
RX_CORPSE_PID = re.compile(r'EXC_CORPSE_NOTIFY\. error code: (-?\d+) for pid (\d+)')
RX_CORPSE = re.compile(r'[Cc]orpse|EXC_CORPSE|exit reason|crashed|ReportCrash|__abort_with_payload|abort_with_reason')
# kernel-only messages in the msgbuf tail (glued together; one regex per message kind)
RX_KMSG = re.compile(r'Process\[(?P<cpid>\d+)\] crashed: [^\x00]*?\.(?: Too many corpses being created\.)?'
                     r'|[\w.-]+\[\d+\] Corpse (?:allowed|failure)[^\x00]*?(?:of \d+|too many \d+)'
                     r'|disallowing unsupported code signature page shift: \d+'
                     r'|unable to create a validated cs_blob object: \d+'
                     r'|[^\x00]{0,60}(?:exit reason|EXC_GUARD|guard exception|killed|jetsam|memorystatus_kill)[^\x00]{0,80}'
                     r'|AMFI: [^\x00]{0,160}|proc \d+: load code signature error [^\x00]{0,80}'
                     r'|[^\x00]{0,40}code signing[^\x00]{0,80}')
RX_PANIC = re.compile(r'panic\(cpu|^panic: |Kernel panic|initproc failed|Debugger called')
RX_EXITCODE = re.compile(r'^EXIT=(\d+)')
RX_MSGBUF = re.compile(r'--- kernel msgbuf ---(.*?)--- end ---', re.S)

CRASH_SIGS = {'SIGILL', 'SIGTRAP', 'SIGABRT', 'SIGEMT', 'SIGFPE', 'SIGBUS', 'SIGSEGV', 'SIGSYS',
              'OS_REASON_DYLD(0x1)', 'OS_REASON_CODESIGNING(0x1)', 'OS_REASON_EXEC(0x1)'}
TRAPNAMES = {0: '#DE', 1: '#DB', 3: '#BP', 6: '#UD', 13: '#GP', 14: '#PF', 17: '#AC', 19: '#XM'}
EXCNAMES = {1: 'EXC_BAD_ACCESS', 2: 'EXC_BAD_INSTRUCTION', 3: 'EXC_ARITHMETIC', 5: 'EXC_SOFTWARE',
            6: 'EXC_BREAKPOINT', 12: 'EXC_GUARD', 13: 'EXC_CORPSE_NOTIFY'}
EXITCODES = {64: 'EX_USAGE', 65: 'EX_DATAERR', 66: 'EX_NOINPUT', 67: 'EX_NOUSER', 69: 'EX_UNAVAILABLE',
             70: 'EX_SOFTWARE', 71: 'EX_OSERR', 72: 'EX_OSFILE', 73: 'EX_CANTCREAT', 74: 'EX_IOERR',
             75: 'EX_TEMPFAIL', 77: 'EX_NOPERM', 78: 'EX_CONFIG'}
# launchd messages that are noise for "last relevant lines"
NOISE = re.compile(r'^(service state: |internal event: |deferred event: |launching: |already handled failed init'
                   r'|Flushed \d+ logs|Exceeded max diagnostic|\(lint\)|This service is defined to be constantly'
                   r'|service spawn deferred|Service only ran for|Doing boot task|Successfully spawned'
                   r'|xpcproxy spawned with pid|spawned with pid|exited due to exit\(0\)|service inactive'
                   r'|Unknown key for plist|This key does not do anything|pending spawn|Last log repeated'
                   r'|xpcproxy exited due to|created$|cleaning up$|shutting down$|uncorking exec source'
                   r'|removing service|service only configured to run once|Did not import service)')
MILESTONES = [
    ('kernel entry', re.compile(r'um_kernel_entry \(machine layer\)')),
    ('AMFI kext policy', re.compile(r'Security policy loaded: Apple Mobile File Integrity')),
    ('Sandbox kext policy', re.compile(r'Security policy loaded: Seatbelt sandbox policy')),
    ('AMFI stand-in', re.compile(r'AMFI stand-in registered|um_amfi: |registered MACF policy um_amfi')),
    ('ignition complete', re.compile(r'ignition sequence complete')),
    ('launchd hello', re.compile(r'hello, launchd')),
    ('Early boot complete', re.compile(r'Early boot complete')),
    ('critical-crash reboot', re.compile(r'rebooting due to critical process')),
    ('launchd shutdown', re.compile(r'userspace reboot requested|shutdown initiated|Shutdown starting'
                                   r'|system shutdown|reboot\(\) called', re.I)),
    ('kernel panic', RX_PANIC),
]


def norm_job(job):
    """'system/com.apple.foo [12]' -> ('com.apple.foo', 12, 'service'); 'keystore-init' -> (.., None, 'boot task')."""
    if job is None:
        return None, None, None
    pid = None
    m = re.match(r'^pid/(\d+) \[(.*)\]$', job)       # launchd per-process domain: "pid/100 [tccd]"
    if m:
        return m.group(2), int(m.group(1)), 'pid'
    m = RX_JOBPID.match(job)
    if m:
        job, pid = m.group('name'), int(m.group('pid'))
    kind = 'other'
    for pfx in ('system/', 'user/', 'gui/', 'login/', 'pid/'):
        if job.startswith(pfx):
            kind = 'service' if pfx == 'system/' else pfx.rstrip('/')
            job = job[len(pfx):]
            job = re.sub(r'^\d+/', '', job)
            break
    else:
        if re.fullmatch(r'[\w.-]+', job) and '.' not in job:
            kind = 'boot task'
    job = re.sub(r'\.[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}$', '.<UUID>', job)
    return job, pid, kind


class Job:
    def __init__(self, name):
        self.name = name
        self.kind = 'other'
        self.pids = []
        self.exits = []            # (pid, how, ms)  from launchd's own lines
        self.ev_exits = []         # from [System Event] lines (used only when the launchd line is missing)
        self.xp_exits = collections.Counter()   # xpcproxy (pre-exec) exits
        self.initfail = collections.Counter()   # initialization failure codes
        self.spawn_errors = collections.Counter()
        self.missing = False
        self.badcpu = False
        self.throttled = 0
        self.lines = collections.deque(maxlen=300)
        self.corpses = 0
        self.first = None

    def add_pid(self, pid):
        if pid is not None and pid not in self.pids:
            self.pids.append(pid)

    def all_exits(self):
        return self.exits if self.exits else self.ev_exits

    @property
    def abnormal(self):
        return [e for e in self.all_exits() if e[1] != 'exit(0)']

    @property
    def crashes(self):
        return [e for e in self.all_exits() if e[1].split(' ')[0] in CRASH_SIGS]

    def ncrash(self):
        """crash exits, or corpse notifications when launchd reported fewer exits (one crash may yield both)"""
        return max(len(self.crashes), self.corpses)

    def failing(self):
        return bool(self.abnormal or self.spawn_errors or self.initfail or self.missing or self.badcpu
                    or self.corpses)

    def severity(self):
        return (self.ncrash(), sum(self.initfail.values()), len(self.abnormal),
                sum(self.spawn_errors.values()), int(not (self.missing or self.badcpu)))

    def status(self):
        if self.missing:
            return 'missing executable'
        if self.badcpu:
            return 'Bad CPU type'
        ex = self.all_exits()
        if self.initfail and (not ex or sum(self.initfail.values()) >= len(ex)):
            code = self.initfail.most_common(1)[0][0]
            err = self.spawn_errors.most_common(1)[0][0] if self.spawn_errors else ''
            return 'xpcproxy init failure %s%s' % (code, (' (' + err + ')') if err else '')
        if self.spawn_errors and not ex:
            return 'spawn failed: ' + self.spawn_errors.most_common(1)[0][0]
        if not ex:
            return 'running' if self.pids else 'never spawned'
        how = ex[-1][1]
        m = re.match(r'exit\((\d+)\)', how)
        if m and int(m.group(1)) in EXITCODES:
            how += ' ' + EXITCODES[int(m.group(1))]
        return how


def parse(path, nlast):
    jobs = collections.OrderedDict()
    st = dict(ufaults=[], sbx=collections.Counter(), sbx_src=collections.Counter(), corpses=collections.Counter(),
              corpse_ex={}, corpse_pids=[], spawnerr=collections.Counter(), missing=collections.OrderedDict(),
              badcpu=collections.OrderedDict(), milestones={}, ps=collections.OrderedDict(), exitcode=None,
              panic=[], crit=[], nlines=0, pid2job={}, nlast=nlast, ld_lines=0, ps_times=[])
    tail = collections.deque(maxlen=12)
    last_uf = None
    ps_t = None

    def job(name, kind=None):
        j = jobs.get(name)
        if j is None:
            j = jobs[name] = Job(name)
        if kind and (j.kind == 'other' or kind != 'other'):
            j.kind = kind
        return j

    def sbx_add(m, src):
        key = (m.group('pol'), m.group('proc'), m.group('act'), m.group('op'), (m.group('tgt') or '').strip()[:140])
        st['sbx'][key] += 1
        st['sbx_src'][src] += 1

    with open(path, 'rb') as f:
        data = f.read().decode('utf-8', 'replace').replace('\r', '')
    msgbufs = RX_MSGBUF.findall(data)
    data = RX_MSGBUF.sub('--- kernel msgbuf (parsed separately) ---\n', data)
    lines = data.split('\n')
    for i in range(len(lines) - 1, 0, -1):      # launchd continuation lines ("  Referenced from: ...")
        if lines[i].startswith('  ') and lines[i - 1].startswith('com.apple.xpc.launchd|'):
            lines[i - 1] += ' /' + lines[i]
            lines[i] = ''
        elif lines[i].startswith('  ') and lines[i - 1].endswith(' /') is False and i >= 2 and \
                lines[i - 1] == '' and lines[i - 2].startswith('com.apple.xpc.launchd|'):
            lines[i - 2] += ' /' + lines[i]
            lines[i] = ''
    for nl, line in enumerate(lines, 1):
        st['nlines'] = nl
        if not line:
            continue
        tail.append(line)
        for name, rx in MILESTONES:
            if name not in st['milestones'] and rx.search(line):
                st['milestones'][name] = (nl, line[:200])
        m = RX_EXITCODE.match(line)
        if m:
            st['exitcode'] = int(m.group(1))
            continue
        if RX_PANIC.search(line) and len(st['panic']) < 20:
            st['panic'].append(line[:300])
        m = RX_UFAULT.search(line)
        if m:
            d = m.groupdict()
            d['frames'] = []
            d['line'] = nl
            st['ufaults'].append(d)
            last_uf = d
            continue
        m = RX_UFRAME.search(line)
        if m:
            if last_uf is not None:
                last_uf['frames'].append(m.group(1))
            continue
        m = RX_PSHDR.search(line)
        if m:
            ps_t = int(m.group(1))
            st['ps_times'].append(ps_t)
            continue
        if line.startswith('xnu-um pslog:'):
            if ps_t is not None and not line.endswith(' procs'):
                for it in RX_PSITEM.finditer(line[len('xnu-um pslog:'):]):
                    pid, ppid, nm, nt, s = int(it.group(1)), int(it.group(2)), it.group(3), int(it.group(4)), \
                        it.group(5)
                    e = st['ps'].setdefault((pid, nm), {'pid': pid, 'ppid': ppid, 'name': nm, 'first': ps_t,
                                                        'last': ps_t, 'maxt': nt, 'state': s})
                    e['last'], e['maxt'], e['state'] = ps_t, max(e['maxt'], nt), s
            continue
        found = False
        for m in RX_SBX.finditer(line):
            sbx_add(m, 'console')
            found = True
        if found:
            continue

        m = RX_LD.match(line)
        sysev = None if m else RX_SYSEV.match(line)
        if m or sysev:
            if m:
                st['ld_lines'] += 1
                name, pid, kind = norm_job(m.group('job'))
                msg, lvl = m.group('msg'), m.group('lvl')
            else:
                name, pid, kind = sysev.group(4), None, 'boot task'
                msg, lvl = sysev.group(5), sysev.group(2).title()
            if name is None:
                name, kind = '(launchd)', 'launchd'
            if kind == 'pid':      # launchd's per-process domain "pid/N [name]": fold into the job owning N
                name = st['pid2job'].get(pid, '%s (pid domain)' % name)
                kind = None
            j = job(name, kind)
            if j.first is None:
                j.first = nl
            if pid is not None:
                j.add_pid(pid)
                st['pid2job'][pid] = name
            sm = RX_SPAWNED.search(msg)
            if sm:
                p = int(sm.group(1) or sm.group(2))
                j.add_pid(p)
                st['pid2job'][p] = name
            em = RX_EXIT.search(msg)
            if em:
                if em.group('code') is not None:
                    how = 'exit(%s)' % em.group('code')
                elif em.group('sig'):
                    how = em.group('sig') + ((' | ' + em.group('sigx').strip()) if em.group('sigx') else '')
                elif em.group('rname'):
                    how = '%s(%s) %s' % (em.group('rname'), em.group('rcode'), (em.group('rdet') or '').strip()[:90])
                else:
                    how = 'abnormal(%s)' % em.group('abn')
                rec = (pid if pid is not None else (j.pids[-1] if j.pids else None), how, em.group('ms'))
                (j.exits if m else j.ev_exits).append(rec)
            xm = RX_XPEXIT.search(msg)
            if xm:
                j.xp_exits[xm.group(1)] += 1
            im = RX_INITFAIL.search(msg)
            if im:
                j.initfail[im.group('code')] += 1
            if RX_THROTTLE.search(msg):
                j.throttled += 1
            mm = RX_MISSING.search(msg)
            if mm:
                jn = norm_job(mm.group(1))[0]
                st['missing'].setdefault(jn, mm.group(2) or '')
                job(jn).missing = True
            cm = RX_CRIT.search(msg)
            if cm:
                st['crit'].append(msg[:200])
            if RX_BADCPU.search(msg):
                j.badcpu = True
                st['badcpu'].setdefault(name, msg[:160])
            else:
                pm = RX_SPAWNERR.search(msg)
                if pm and m:     # count once (the launchd line), not again for [System Event]
                    err = (pm.group('err') or pm.group('err2') or '').strip()
                    j.spawn_errors[err] += 1
                    st['spawnerr'][(name, pm.group('path'), err)] += 1
            if not NOISE.match(msg) and (m or not st['ld_lines']):
                j.lines.append('%s %s: %s' % (m.group('ts')[11:23] if m else '[ev]', lvl, msg[:260]))
            continue
        mm = RX_MISSING.search(line)
        if mm:
            jn = norm_job(mm.group(1))[0]
            st['missing'].setdefault(jn, mm.group(2) or '')
            job(jn).missing = True
            continue
        if RX_CORPSE.search(line) and not line.startswith(('xnu-um:', 'Kernel boot args')):
            cp = RX_CORPSE_PID.search(line)
            if cp:
                st['corpse_pids'].append((int(cp.group(2)), int(cp.group(1)), nl))
            key = re.sub(r'\b\d+\b', 'N', line)[:160]
            st['corpses'][key] += 1
            st['corpse_ex'].setdefault(key, (nl, line[:300]))
    st['kmsg'] = collections.Counter()
    st['kmsg_ex'] = {}
    for mb in msgbufs:
        flat = re.sub(r'\n?\[ *\d+\.\d+\]: ', '\x00', mb).replace('\n', '\x00')
        for m in RX_SBX.finditer(flat.replace('\x00', '')):
            sbx_add(m, 'msgbuf')
        for m in RX_KMSG.finditer(flat):
            txt = m.group(0)
            if m.group('cpid'):
                st['corpse_pids'].append((int(m.group('cpid')), 0, 0))
            key = re.sub(r'\b\d+\b', 'N', txt)[:140]
            st['kmsg'][key] += 1
            st['kmsg_ex'].setdefault(key, txt[:240])
    for pid, code, nl in st['corpse_pids']:
        jn = st['pid2job'].get(pid)
        if jn:
            jobs[jn].corpses += 1
    st['jobs'] = jobs
    st['tail'] = list(tail)
    return st


def esc(s):
    return s.replace('|', '\\|')


def report(r, path, show_all, out):
    w = out.write
    jobs = r['jobs']
    w('# Boot report: `%s`\n\n' % path)
    w('%d lines, %d launchd log lines (launchd_log_serial%s). EXIT=%s%s.\n\n' % (
        r['nlines'], r['ld_lines'], '' if r['ld_lines'] else ' NOT set: only boot tasks are visible',
        r['exitcode'], {124: ' (timeout)', 134: ' (kernel panic / host abort)', 0: ' (halt)',
                        82: ' (restart)'}.get(r['exitcode'], '')))
    w('## Milestones\n\n| milestone | line | text |\n|---|---|---|\n')
    for name, _ in MILESTONES:
        if name in r['milestones']:
            nl, t = r['milestones'][name]
            w('| %s | %d | `%s` |\n' % (name, nl, esc(t[:150])))
        else:
            w('| %s | - | not seen |\n' % name)
    if r['crit']:
        w('\nCritical-process lines:\n```\n%s\n```\n' % '\n'.join(r['crit'][:5]))
    if r['panic']:
        w('\nPanic lines:\n```\n%s\n```\n' % '\n'.join(r['panic'][:8]))
    w('\nLast console lines:\n```\n%s\n```\n' % '\n'.join(l[:200] for l in r['tail'][-6:]))

    real = [j for j in jobs.values() if j.name != '(launchd)']
    failing = sorted((j for j in real if j.failing()), key=lambda j: j.severity(), reverse=True)
    ok = [j for j in real if not j.failing()]
    w('\n## Jobs: %d seen, %d failing\n\n' % (len(real), len(failing)))
    w('crash = SIGILL/SIGTRAP/SIGABRT/SIGFPE/SIGBUS/SIGSEGV/SIGSYS exit or a corpse notification for one of its pids; '
      'init fail = xpcproxy could not exec the program (launchd "initialization failure").\n\n')
    w('| job | kind | pids | last status | abnormal exits | crashes | init fail | throttled | exit kinds | '
      'last relevant line |\n|---|---|---|---|---|---|---|---|---|---|\n')
    for j in failing:
        kinds = collections.Counter(e[1] for e in j.abnormal)
        kinds.update({'spawn: ' + k: v for k, v in j.spawn_errors.items()})
        pids = ','.join(str(p) for p in j.pids[:5]) + (',..,%d (%d)' % (j.pids[-1], len(j.pids))
                                                         if len(j.pids) > 5 else '')
        last = j.lines[-1] if j.lines else ''
        w('| %s | %s | %s | %s | %d | %d | %d | %d | %s | `%s` |\n' % (
            j.name, j.kind, pids or '-', esc(j.status()), len(j.abnormal), j.ncrash(),
            sum(j.initfail.values()), j.throttled, esc('; '.join('%s x%d' % kv for kv in kinds.most_common(3))),
            esc(last[:150])))
    if show_all:
        w('\n### Jobs without failures (%d)\n\n| job | kind | pids | status |\n|---|---|---|---|\n' % len(ok))
        for j in ok:
            w('| %s | %s | %s | %s |\n' % (j.name, j.kind, ','.join(map(str, j.pids[:6])) or '-', j.status()))
    else:
        w('\n%d jobs without failures: %s\n' % (len(ok), ', '.join(sorted(j.name for j in ok))))

    w('\n### Last relevant lines of failing jobs (up to %d each)\n\n' % r['nlast'])
    for j in failing:
        rel = list(j.lines)[-r['nlast']:]
        if not rel or j.missing:
            continue
        w('**%s** (pids %s)\n```\n%s\n```\n' % (j.name, ','.join(map(str, j.pids[-8:])) or '-', '\n'.join(rel)))

    uf = r['ufaults']
    w('\n## User traps (um_ufault_log): %d reports\n\n' % len(uf))
    if uf:
        g = collections.OrderedDict()
        for d in uf:
            g.setdefault((d['name'], d['trap'], d['rip']), []).append(d)
        w('| process | pids | job | trap | exc | rip | addr | count | frames (first report) |\n'
          '|---|---|---|---|---|---|---|---|---|\n')
        for (nm, trap, rip), ds in g.items():
            d = ds[0]
            pids = sorted({int(x['pid']) for x in ds})
            jn = sorted({r['pid2job'].get(p, '?') for p in pids})
            w('| %s | %s | %s | %s %s err %s | %s | %s | %s | %d | %s |\n' % (
                nm, ','.join(map(str, pids)), ','.join(jn), trap, TRAPNAMES.get(int(trap), ''), d['err'],
                EXCNAMES.get(int(d['exc']), d['exc']), rip, d['addr'], len(ds), ' '.join(d['frames'][:8])))

    w('\n## Sandbox / platform-policy denials: %d (console %d, msgbuf tail %d), %d distinct\n\n' % (
        sum(r['sbx'].values()), r['sbx_src']['console'], r['sbx_src']['msgbuf'], len(r['sbx'])))
    if r['sbx']:
        w('The msgbuf is the tail of the kernel log ring printed at exit, so its counts are a lower bound.\n\n')
        w('| policy | process | action | operation | target | count |\n|---|---|---|---|---|---|\n')
        for (pol, proc, act, op, tgt), n in r['sbx'].most_common(60):
            w('| %s | %s | %s | %s | `%s` | %d |\n' % (pol, proc, act, op, esc(tgt), n))

    w('\n## Corpse / crash / exit-reason lines: %d, %d distinct\n\n' % (sum(r['corpses'].values()), len(r['corpses'])))
    for k, n in r['corpses'].most_common(40):
        w('- %dx `%s`\n' % (n, esc(r['corpse_ex'][k][1][:220])))
    if r['corpse_pids']:
        g = collections.Counter(r['pid2job'].get(p, 'pid %d (no launchd job)' % p) for p, _, _ in r['corpse_pids'])
        w('\nCorpse notifications by job: %s\n' % ', '.join('%s x%d' % kv for kv in g.most_common()))

    w('\n## Kernel-only messages in the msgbuf tail (corpses, code signing, kills): %d distinct\n\n' % len(r['kmsg']))
    for k, n in r['kmsg'].most_common(40):
        w('- %dx `%s`\n' % (n, esc(r['kmsg_ex'][k][:220])))

    w('\n## Missing executable: %d jobs\n\n' % len(r['missing']))
    if r['missing']:
        w(', '.join('%s%s' % (jn, (' (`%s`)' % ex) if ex else '') for jn, ex in r['missing'].items()) + '\n')
    w('\n## Bad CPU type: %d jobs\n\n' % len(r['badcpu']))
    for jn, msg in r['badcpu'].items():
        w('- %s: `%s`\n' % (jn, esc(msg)))
    w('\n## posix_spawn errors (other than Bad CPU type): %d distinct\n\n' % len(r['spawnerr']))
    if r['spawnerr']:
        w('| job | path | error | count |\n|---|---|---|---|\n')
        for (jn, p, e), n in r['spawnerr'].most_common(80):
            w('| %s | `%s` | %s | %d |\n' % (jn, p, esc(e), n))

    ps = r['ps']
    if ps:
        last_t = max(r['ps_times'])
        byname = collections.defaultdict(list)
        for e in ps.values():
            byname[e['name']].append(e)
        alive = [e for e in ps.values() if e['last'] == last_t]
        w('\n## pslog: listings at t=%s s; %d (pid, name) pairs\n\n' % (','.join(map(str, r['ps_times'])), len(ps)))
        w('Alive at t=%ds: %d processes: %s\n\n' % (last_t, len(alive), ' '.join(
            '%s[%d]%dt%s' % (e['name'], e['pid'], e['maxt'], e['state']) for e in sorted(alive, key=lambda e: e['pid']))))
        multi = sorted(((n, es) for n, es in byname.items() if len(es) > 1), key=lambda kv: -len(kv[1]))
        w('Names seen with more than one pid across listings (respawns): %s\n' % (
            ', '.join('%s x%d' % (n, len(es)) for n, es in multi) or 'none'))


def to_json(r):
    jobs = {}
    for j in r['jobs'].values():
        jobs[j.name] = dict(kind=j.kind, pids=j.pids, exits=[list(e) for e in j.all_exits()],
                            initfail=dict(j.initfail), spawn_errors=dict(j.spawn_errors), missing=j.missing,
                            badcpu=j.badcpu, status=j.status(), crashes=j.ncrash(),
                            abnormal=len(j.abnormal), throttled=j.throttled, failing=j.failing(),
                            last_lines=list(j.lines)[-r['nlast']:])
    return dict(exitcode=r['exitcode'], nlines=r['nlines'], milestones={k: v[1] for k, v in r['milestones'].items()},
                jobs=jobs, ufaults=r['ufaults'],
                sandbox=[dict(policy=k[0], proc=k[1], action=k[2], op=k[3], target=k[4], count=n)
                         for k, n in r['sbx'].most_common()],
                corpses=[dict(line=r['corpse_ex'][k][1], count=n) for k, n in r['corpses'].most_common()],
                corpse_pids=[dict(pid=p, code=c, job=r['pid2job'].get(p)) for p, c, _ in r['corpse_pids']],
                missing=r['missing'], badcpu=r['badcpu'],
                spawn_errors=[dict(job=k[0], path=k[1], error=k[2], count=n) for k, n in r['spawnerr'].most_common()],
                pslog=list(r['ps'].values()))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('log')
    ap.add_argument('--json', help='also write the parsed data as JSON to this file')
    ap.add_argument('--lines', type=int, default=5, help='last relevant lines per failing job [5]')
    ap.add_argument('--all-jobs', action='store_true', help='list the non-failing jobs as a table too')
    a = ap.parse_args()
    r = parse(a.log, a.lines)
    report(r, a.log, a.all_jobs, sys.stdout)
    if a.json:
        with open(a.json, 'w') as f:
            json.dump(to_json(r), f, indent=1, default=str)


if __name__ == '__main__':
    main()
