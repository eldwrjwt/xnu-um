#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Privileged-instruction scan shared by md-analyze.py (report) and link.sh (strict check).

CLI (strict mode, used by link.sh):
    privscan.py <arch> <objlist> <allowlist> <cache.json> <report.txt>
Scans every object in <objlist>; any privileged instruction not matched by <allowlist> is printed and the exit
status is 1. Results are cached per object (path, sha256 of the content), so relinks only disassemble changed objects.

Allowlist lines:  <object-or-source-glob> <function-glob> <insn,insn|*>   # reason
  object glob matches the object path (fnmatch, e.g. '*/machine-x86_64-um_cpuregs.c.o'); function glob the symbol;
  instruction names as reported, spaces written as '_' (e.g. mov_crN).
"""
import collections
import fnmatch
import hashlib
import json
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

OBJDUMP = os.environ.get('OBJDUMP', 'llvm-objdump-19')

# x86 instructions that fault (or misbehave) at CPL3 in a Linux process.
X86_PRIV = {
    'cli': 'IF mask', 'sti': 'IF mask', 'hlt': 'halt', 'rdmsr': 'MSR', 'wrmsr': 'MSR', 'invlpg': 'TLB', 'invpcid': 'TLB',
    'lgdt': 'descriptor', 'lidt': 'descriptor', 'lldt': 'descriptor', 'ltr': 'descriptor', 'swapgs': 'gs swap',
    'sysret': 'syscall return', 'sysretq': 'syscall return', 'sysexit': 'sysenter return', 'iret': 'iret (kernel→user)',
    'iretq': 'iret (kernel→user)', 'wbinvd': 'cache', 'invd': 'cache', 'xsetbv': 'XCR0', 'rdpmc': 'PMC', 'clts': 'CR0.TS',
    'lmsw': 'CR0', 'monitor': 'mwait', 'mwait': 'mwait', 'xsaves': 'xsaves', 'xrstors': 'xrstors', 'stac': 'SMAP',
    'clac': 'SMAP', 'vmxon': 'VMX', 'vmxoff': 'VMX', 'vmptrld': 'VMX', 'vmclear': 'VMX', 'vmlaunch': 'VMX',
    'vmresume': 'VMX', 'vmread': 'VMX', 'vmwrite': 'VMX', 'invept': 'VMX', 'invvpid': 'VMX', 'rdtscp': None,
    'sgdt': 'UMIP', 'sidt': 'UMIP', 'sldt': 'UMIP', 'str': 'UMIP', 'smsw': 'UMIP', 'wrfsbase': 'FSGSBASE (ok if CR4.FSGSBASE)',
    'wrgsbase': 'FSGSBASE (ok if CR4.FSGSBASE)', 'rdgsbase': None, 'rdfsbase': None, 'encls': 'SGX', 'pconfig': 'MKTME',
    'senduipi': None, 'wrpkru': None, 'tpause': None,
}
X86_IO = re.compile(r'^(in|out)(s?[bwl]?)$')
X86_CR = re.compile(r'%(cr[0-9]|dr[0-9]|db[0-9])\b')
A64_PRIV = re.compile(r'^(msr|mrs|tlbi|dc|ic|at|eret|hvc|smc|wfi|sys|sysl)\b')
A64_EL0_OK_SYSREG = re.compile(r'(tpidr_el0|tpidrro_el0|nzcv|fpcr|fpsr|cntvct_el0|cntfrq_el0|dit|ssbs|tco|cntvctss_el0)\b', re.I)


# allowed at CPL3 on this host (CR4.FSGSBASE is set by Linux >= 5.9; /proc/cpuinfo has fsgsbase): reported, never fatal
X86_USER_OK = {'wrfsbase', 'wrgsbase'}


def run(cmd):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True).stdout


def disasm(obj, arch):
    # --macho honours LC_DATA_IN_CODE: x86_64 jump tables live in __text and decode as cli/sti/in/out otherwise
    funcs = collections.defaultdict(set)
    cur = None
    for line in run([OBJDUMP, '--macho', '-d', '--no-show-raw-insn', '--no-leading-addr', str(obj)]).splitlines():
        if line.endswith(':') and line.startswith('_') or (line.endswith(':') and not line.startswith('\t') and ' ' not in line):
            cur = line[:-1]
            continue
        s = line.strip()
        if not s or cur is None:
            continue
        mnem = s.split()[0]
        rest = s[len(mnem):]
        if arch == 'x86_64':
            if mnem in X86_PRIV and X86_PRIV[mnem]:
                funcs[cur].add(mnem)
            elif X86_IO.match(mnem) and ('%dx' in rest or '$' in rest or mnem.startswith(('ins', 'outs'))):
                funcs[cur].add(mnem)
            elif mnem.startswith('mov') and X86_CR.search(rest):
                funcs[cur].add('mov ' + X86_CR.search(rest).group(1)[:2] + 'N')
        else:
            if A64_PRIV.match(mnem):
                # xnu-um: TPIDR_EL0 is the vCPU host thread's TLS pointer, so a kernel write corrupts the host;
                # TPIDRRO_EL0 is read-only at EL0 (a write is UNDEFINED)
                if mnem == 'msr' and re.match(r'\s*(tpidr_el0|tpidrro_el0)\b', rest, re.I):
                    funcs[cur].add('msr ' + rest.split(',')[0].strip())
                    continue
                if mnem in ('mrs', 'msr') and A64_EL0_OK_SYSREG.search(rest):
                    continue
                if mnem == 'dc' and re.search(r'\b(cvau|civac|cvac|zva|cvap)\b', rest):
                    continue
                if mnem == 'ic' and 'ivau' in rest:
                    continue
                # P-A64-TLS1: mrs is keyed by its system register (operand 2), the rest by operand 1
                ops = [o.strip() for o in rest.split(',')]
                key = ops[1] if mnem == 'mrs' and len(ops) > 1 else ops[0]
                funcs[cur].add(mnem + (' ' + key if mnem in ('mrs', 'msr', 'tlbi', 'dc', 'ic', 'at') else ''))
    return {k: sorted(v) for k, v in funcs.items()}



def load_allow(path):
    rules = []
    if path and os.path.exists(path):
        for line in open(path):
            line = line.split('#', 1)[0].strip()
            if not line:
                continue
            f = line.split()
            if len(f) < 3:
                continue
            rules.append((f[0], f[1], set(f[2].split(','))))
    return rules


def allowed(rules, obj, func, insn):
    for og, fg, ins in rules:
        if fnmatch.fnmatch(obj, og) and fnmatch.fnmatch(func, fg) and ('*' in ins or insn.replace(' ', '_') in ins):
            return True
    return False


def main():
    arch, objlist, allow, cache_p, report = sys.argv[1:6]
    objs = [l.strip() for l in open(objlist) if l.strip()]
    try:
        cache = json.load(open(cache_p))
    except Exception:
        cache = {}

    def key(o):   # content hash: an object rewritten with the same size and mtime is still rescanned
        with open(o, 'rb') as f:   # 'v3:': A64 mrs keying (P-A64-TLS1), then TPIDR*_EL0 writes (smc K1): older results are stale
            return 'v3:' + hashlib.sha256(f.read()).hexdigest()

    todo = [o for o in objs if cache.get(o, {}).get('k') != key(o)]
    with ThreadPoolExecutor(max_workers=os.cpu_count() or 8) as ex:
        for o, r in zip(todo, ex.map(lambda o: disasm(o, arch), todo)):
            cache[o] = {'k': key(o), 'priv': r}
    json.dump({o: cache[o] for o in objs}, open(cache_p, 'w'))
    rules = load_allow(allow)
    bad, ok = [], []
    for o in objs:
        for fn, insns in sorted(cache[o]['priv'].items()):
            for i in insns:
                (ok if (i in X86_USER_OK or allowed(rules, o, fn, i)) else bad).append(f'{o} {fn} {i}')
    with open(report, 'w') as f:
        f.write(f'# privileged-instruction scan: {len(objs)} objects, {len(todo)} disassembled, '
                f'{len(bad)} violations, {len(ok)} allowed\n')
        for b in bad:
            f.write('VIOLATION ' + b + '\n')
        for a in ok:
            f.write('allowed   ' + a + '\n')
    print(f'[privscan] {len(objs)} objects ({len(todo)} disassembled): {len(bad)} violations, {len(ok)} allowed -> {report}')
    for b in bad[:40]:
        print('[privscan] VIOLATION ' + b)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
