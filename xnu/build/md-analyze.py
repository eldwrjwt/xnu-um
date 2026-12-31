#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Machine-layer boundary analysis of an XNU object tree (x86_64 first; arm64 tables included).

Usage: md-analyze.py <objdir e.g. out/x86_64/obj/DEVELOPMENT_X86_64> <src root> <out.md> [<out.json>]

For every object in the component filelists:
  * source file (from <obj>.json compile record)
  * defined / undefined external symbols (llvm-nm)
  * per function: privileged / user-mode-problematic instructions (llvm-objdump)
  * 32-bit absolute relocations (cannot be satisfied at an arbitrary user load address)
Objects are split into MD (machine dependent dirs) and MI. The report lists every MD symbol that MI code
references, grouped by subsystem, with a proposed action: keep (pure, EL0/CPL3-safe), replace (privileged or
hardware specific: the um machine layer implements it), stub (not needed for um boot; UM-STUB panic).
"""
import collections
import json
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from privscan import X86_PRIV, X86_IO, X86_CR, A64_PRIV, A64_EL0_OK_SYSREG, disasm  # noqa: E402,F401

OBJDIR, SRCROOT, OUTMD = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
OUTJSON = Path(sys.argv[4]) if len(sys.argv) > 4 else OUTMD.with_suffix('.json')
NM = os.environ.get('NM', 'llvm-nm-19')
OBJDUMP = os.environ.get('OBJDUMP', 'llvm-objdump-19')
OTOOL = os.environ.get('OTOOL', '/opt/unixnu-linux/CommandLineTools/usr/bin/otool')
COMPONENTS = ['osfmk', 'bsd', 'libkern', 'iokit', 'pexpert', 'libsa', 'security', 'san']
KCONF = os.environ.get('UM_KERNEL_CONFIG', 'DEVELOPMENT')

MD_DIRS = ('osfmk/i386/', 'osfmk/x86_64/', 'osfmk/kdp/ml/', 'pexpert/i386/', 'bsd/dev/i386/', 'bsd/dev/x86_64/',
           'iokit/Kernel/x86_64/', 'iokit/Kernel/i386/', 'san/memory/kasan-x86_64',
           'osfmk/arm/', 'osfmk/arm64/', 'pexpert/arm', 'bsd/dev/arm', 'iokit/Kernel/arm')

def run(cmd):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True).stdout


def objects():
    out = []
    for comp in COMPONENTS:
        fl = OBJDIR / comp / KCONF / f'{comp}.filelist'
        if not fl.exists():
            continue
        for line in fl.read_text().split():
            p = Path(line) if os.path.isabs(line) else OBJDIR / line
            out.append((comp, p))
    for extra in ('lastkerneldataconst.o', 'lastkernelconstructor.o', 'nonlto.o', 'version.o'):
        if (OBJDIR / extra).exists():
            out.append(('top', OBJDIR / extra))
    return out


def source_of(obj):
    js = Path(str(obj) + '.json')
    if js.exists():
        try:
            t = js.read_text().rstrip().rstrip(',')
            f = json.loads(t)['file']
            s = str(f)
            for marker in ('/xnu/src/', '/xnu-work/'):
                if marker in s:
                    return s.split(marker, 1)[1]
            return s
        except Exception:
            pass
    return obj.name


def nm(obj):
    defined, undef = {}, set()
    for line in run([NM, '-P', '-g', str(obj)]).splitlines():
        parts = line.split()
        if len(parts) < 2:
            continue
        name, typ = parts[0], parts[1]
        if typ == 'U':
            undef.add(name)
        else:
            defined[name] = typ
    return defined, undef


def abs32(obj, arch):
    if arch != 'x86_64':
        return []
    hits = []
    sect = None
    sub_at = set()   # SUBTRACTOR+UNSIGNED pairs are label differences (jump tables): position independent
    for line in run([OTOOL, '-rv', str(obj)]).splitlines():
        if line.startswith('Relocation information'):
            sect = line.split('(')[1].split(')')[0]
            sub_at = set()
            continue
        parts = line.split()
        # address pcrel length extern type scattered symbolnum/value
        if len(parts) >= 6 and parts[1] == 'False' and parts[2] == 'long' and parts[4] == 'SUB':
            sub_at.add(parts[0])
        elif len(parts) >= 6 and parts[1] == 'False' and parts[2] == 'long' and parts[4] == 'UNSIGND' \
                and parts[0] not in sub_at:
            hits.append(f'{sect}: {parts[-1]}')
    return hits


def main():
    arch = 'x86_64' if 'X86_64' in OBJDIR.name else 'arm64'
    objs = objects()

    def info(item):
        comp, obj = item
        src = source_of(obj)
        d, u = nm(obj)
        return {'comp': comp, 'obj': str(obj.relative_to(OBJDIR)) if str(obj).startswith(str(OBJDIR)) else str(obj),
                'src': src, 'md': src.startswith(MD_DIRS), 'def': d, 'undef': sorted(u),
                'priv': disasm(obj, arch), 'abs32': abs32(obj, arch)}

    with ThreadPoolExecutor(max_workers=os.cpu_count() or 8) as ex:
        db = list(ex.map(info, objs))

    definer = {}
    for o in db:
        for s in o['def']:
            definer.setdefault(s, o)
    refs = collections.defaultdict(set)   # md symbol -> MI sources referencing it
    for o in db:
        if o['md']:
            continue
        for s in o['undef']:
            d = definer.get(s)
            if d is not None and d['md']:
                refs[s].add(o['src'])
    known = set(definer)
    fh = OBJDIR.parent.parent / 'firehose' / 'firehose_buffer.o'   # libfirehose_kernel (compile.sh step 1b)
    if fh.exists():
        known |= set(nm(fh)[0])
    alias = OBJDIR / 'all-alias.exp'
    if alias.exists():
        for line in alias.read_text().splitlines():
            f = line.split()
            if len(f) >= 2 and f[0] in known:
                known.add(f[1])
    synth = re.compile(r'^(section|segment)\$(start|end)\$|^___dso_handle$|^__mh_execute_header$')  # ld64 / link.sh
    undefined_all = sorted({s for o in db for s in o['undef'] if s not in known and not synth.match(s)})

    by_src = collections.defaultdict(list)
    for s, users in refs.items():
        by_src[definer[s]['src']].append((s, users))

    md_objs = [o for o in db if o['md']]
    mi_priv = [o for o in db if not o['md'] and o['priv']]
    json.dump({'arch': arch, 'objects': db, 'undefined_external': undefined_all}, OUTJSON.open('w'), indent=0)

    L = []
    w = L.append
    w(f'# MD-SYMBOLS ({arch}) — machine-layer boundary of the xnu-um kernel build')
    w('')
    w(f'Generated by `xnu/build/md-analyze.py` from `{OBJDIR}` (status: host-verified tool output; the')
    w('keep/replace/stub column is a proposal from `xnu/build/md-policy.json` + instruction scan, review it).')
    w('')
    w(f'- objects: {len(db)} total, {len(md_objs)} machine-dependent, {len(db)-len(md_objs)} machine-independent')
    w(f'- MD symbols referenced by MI code: {len(refs)} (in {len(by_src)} MD source files)')
    w(f'- MI objects containing privileged instructions (inlined MD headers): {len(mi_priv)}')
    w(f'- external symbols nobody defines (need stubs/archives even with all MD code): {len(undefined_all)}')
    w('')
    policy = json.loads((Path(__file__).parent / 'md-policy.json').read_text()).get(arch, {})

    def action(src, sym, privfuncs):
        for pat, act in policy.get('symbols', {}).items():
            if re.fullmatch(pat, sym):
                return act
        for pat, act in policy.get('files', {}).items():
            if re.fullmatch(pat, src):
                if act == 'auto':
                    break
                return act
        return 'replace (privileged insn)' if sym in privfuncs else 'keep'

    groups = collections.defaultdict(list)
    for src in by_src:
        g = 'other'
        for pat, name in policy.get('groups', {}).items():
            if re.fullmatch(pat, src):
                g = name
                break
        groups[g].append(src)
    w('## MD symbols needed by MI code, by subsystem')
    w('')
    w('Format: `symbol` (MI users) — action [privileged instructions in that function]')
    w('')
    for g in sorted(groups):
        w(f'### {g}')
        w('')
        for src in sorted(groups[g]):
            o = next(x for x in md_objs if x['src'] == src)
            fpol = next((a for p, a in policy.get('files', {}).items() if re.fullmatch(p, src)), 'auto')
            pf = o['priv']
            w(f'#### `{src}` — file policy: {fpol}; functions with privileged insns: {len(pf)}')
            for s, users in sorted(by_src[src]):
                pi = pf.get(s, [])
                u = sorted(users)
                us = ', '.join(Path(x).name for x in u[:4]) + (f' +{len(u)-4}' if len(u) > 4 else '')
                w(f'- `{s}` ({us}) — {action(src, s, pf)}' + (f' [{", ".join(pi)}]' if pi else ''))
            w('')
    w('## Privileged instructions in MD files (all functions, not only MI-visible ones)')
    w('')
    for o in sorted(md_objs, key=lambda x: x['src']):
        if o['priv']:
            w(f'- `{o["src"]}`: ' + '; '.join(f'{f}: {",".join(i)}' for f, i in sorted(o['priv'].items())))
    w('')
    w('## Privileged instructions inside MI objects (from inlined machine headers / inline asm)')
    w('')
    w('These cannot be fixed by replacing MD files: the header or MI source must change (patch in xnu/patches/um).')
    w('')
    for o in sorted(mi_priv, key=lambda x: x['src']):
        w(f'- `{o["src"]}`: ' + '; '.join(f'{f}: {",".join(i)}' for f, i in sorted(o['priv'].items())))
    w('')
    a32 = [o for o in db if o['abs32']]
    w('## 32-bit absolute relocations (break at an arbitrary user load address)')
    w('')
    for o in sorted(a32, key=lambda x: x['src']):
        w(f'- `{o["src"]}`: {len(o["abs32"])} — ' + ', '.join(sorted(set(o['abs32']))[:6]))
    w('')
    w('## External symbols no XNU object defines (after -alias_list, libfirehose_kernel and ld-synthesized symbols)')
    w('')
    w(', '.join(f'`{s}`' for s in undefined_all))
    w('')
    OUTMD.write_text('\n'.join(L) + '\n')
    print(f'{OUTMD}: {len(refs)} MD symbols used by MI, {len(mi_priv)} MI objects with priv insns, {len(a32)} objects with abs32 relocs')


main()
