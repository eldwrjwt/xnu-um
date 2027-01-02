#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate UM-STUB definitions for every external symbol the link set references but nobody defines.

Usage: gen-stubs.py <arch> <objlist.txt> <excluded-objlist.txt> <out.c> <out.json> [corecrypto]

corecrypto: the objects of corecrypto are in objlist.txt (for the allowlist, see its first lines).

* function (referenced by a branch relocation, or defined as text by an excluded XNU object):
      void f(void) { um_stub_hit("<sym>"); }
* data (only address/GOT references): zero-filled storage, size taken from the excluded XNU object that
  defined it (distance to the next symbol / section end), else UM_STUB_DATA_DEFAULT bytes.
* weak-only references: absolute 0 (as Xcode's ld does for a weak import nothing defines).
"""
import json
import os
import re
import subprocess
import sys
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor

arch, objlist, exlist, out_c, out_json = sys.argv[1:6]
parts = set(sys.argv[6:])
NM = os.environ.get('NM', 'llvm-nm-19')
OTOOL = os.environ.get('OTOOL', '/opt/unixnu-linux/CommandLineTools/usr/bin/otool')
OBJDUMP = os.environ.get('OBJDUMP', 'llvm-objdump-19')
DEFAULT_DATA = int(os.environ.get('UM_STUB_DATA_DEFAULT', '4096'))


def run(cmd):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True).stdout


TREE = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def rel(p):
    """An object path in the json: relative to the tree, so the file does not depend on the tree's folder name."""
    if p and os.path.abspath(p).startswith(TREE + os.sep):
        return os.path.relpath(os.path.abspath(p), TREE)
    return p


def read_list(p):
    return [l.strip() for l in open(p) if l.strip()] if p and os.path.exists(p) else []


objs = read_list(objlist)
excluded = read_list(exlist)


def nm(o):
    d, u, w = set(), set(), set()
    for line in run([NM, '-P', '-g', o]).splitlines():
        f = line.split()
        if len(f) < 2:
            continue
        if f[1] == 'U':
            u.add(f[0])
        elif f[1] in ('w', 'v') and len(f) == 2:
            w.add(f[0])
        else:
            d.add(f[0])
    return o, d, u, w


with ThreadPoolExecutor(max_workers=os.cpu_count() or 8) as ex:
    res = list(ex.map(nm, objs))
defined, refs, weakrefs = set(), defaultdict(set), defaultdict(set)
for o, d, u, w in res:
    defined |= d
    for s in u:
        refs[s].add(o)
    for s in w:
        weakrefs[s].add(o)
# -alias_list entries ("<existing> <alias>"): the alias is defined iff its target is.
for ap in os.environ.get('UM_ALIAS_LISTS', '').split(':'):
    if ap and os.path.exists(ap):
        for line in open(ap):
            f = line.split()
            if len(f) >= 2 and not f[0].startswith('#') and f[0] in defined:
                defined.add(f[1])
# symbols ld64 synthesizes itself (section$/segment$ boundaries, ___dso_handle) or that link.sh aliases.
SYNTH = re.compile(r'^(section|segment)\$(start|end)\$|^___dso_handle$|^__mh_execute_header$')
missing = sorted(s for s in (set(refs) | set(weakrefs)) - defined if not SYNTH.match(s))


# what excluded XNU objects said about these symbols
def ex_info(o):
    info = {}
    syms = []
    for line in run([NM, '-P', '-n', '--defined-only', o]).splitlines():
        f = line.split()
        if len(f) >= 3:
            try:
                syms.append((f[0], f[1], int(f[2], 16)))
            except ValueError:
                pass
    sects = []
    for line in run([OBJDUMP, '-h', o]).splitlines():
        f = line.split()
        if len(f) >= 4 and f[0].isdigit():
            try:
                sects.append((int(f[3], 16), int(f[3], 16) + int(f[2], 16)))
            except ValueError:
                pass
    addrs = sorted(set(a for _, _, a in syms) | set(e for _, e in sects))
    for name, typ, addr in syms:
        nxt = next((a for a in addrs if a > addr), addr + DEFAULT_DATA)
        end = next((e for s, e in sects if s <= addr < e), nxt)
        info[name] = (typ, max(8, min(nxt, end) - addr), o)
    return info


exdef = {}
with ThreadPoolExecutor(max_workers=os.cpu_count() or 8) as ex:
    for i in ex.map(ex_info, excluded):
        exdef.update(i)

missing_set = set(missing)
branch = set()
referencing = sorted({o for s in missing for o in refs.get(s, ())})


def relocs(o):
    hits = set()
    for line in run([OTOOL, '-rv', o]).splitlines():
        f = line.split()
        if len(f) >= 6 and f[-1] in missing_set and ('BR' in f[4] or f[4] == 'BRANCH'):
            hits.add(f[-1])
    return hits


with ThreadPoolExecutor(max_workers=os.cpu_count() or 8) as ex:
    for h in ex.map(relocs, referencing):
        branch |= h

kinds = {}
for s in missing:
    if s not in refs:                       # only weak references
        kinds[s] = ('zero', 0)
    elif s in branch:
        kinds[s] = ('func', 0)
    elif s in exdef:
        typ, size, _ = exdef[s]
        kinds[s] = ('func', 0) if typ in ('T', 't') else ('data', size)
    elif s.startswith(('__ZTV', '__ZTI', '__ZTS')) or s.endswith(('gMetaClassE', '10superClassE')):
        kinds[s] = ('data', 256)
    else:
        kinds[s] = ('data', DEFAULT_DATA)


def cname(i):
    return f'um_stub_{i}'


L = ['/* GENERATED by xnu/build/gen-stubs.py — do not edit. SPDX-License-Identifier: BSD-2-Clause-Patent',
     f' * {len(missing)} symbols: ' + ', '.join(f'{k}={sum(1 for v in kinds.values() if v[0] == k)}' for k in ('func', 'data', 'zero')) + ' */',
     '#include "../../um_stubs.h"', '']
asm = []
for i, s in enumerate(missing):
    k, size = kinds[s]
    esc = s.replace('"', '\\"')
    if k == 'func':
        L.append(f'__attribute__((used, noinline)) void {cname(i)}(void) __asm__("{esc}");')
        L.append(f'void {cname(i)}(void) {{ um_stub_hit("{esc[1:]}"); }}')
    elif k == 'data':
        L.append(f'__attribute__((used, aligned(16))) char {cname(i)}[{size}] __asm__("{esc}");')
    else:
        asm.append(f'.globl {s}\n.set {s}, 0')
if asm:
    L.append('__asm__(' + ' '.join(json.dumps(a + '\n') for a in asm) + ');')
open(out_c, 'w').write('\n'.join(L) + '\n')
json.dump({'count': len(missing), 'symbols': {s: {'kind': kinds[s][0], 'size': kinds[s][1],
           'from_excluded': rel(exdef.get(s, (None, None, None))[2]),
           'referenced_by': sorted(rel(o) for o in refs.get(s, set()))[:5]} for s in missing}},
          open(out_json, 'w'), indent=1)
print(f'[stubs] {len(missing)} missing symbols -> {out_c}')

# Guard: the stubbed set must equal xnu/config/stubs-allow-<arch>.txt exactly, without the lines for a part that is not
# linked. A symbol that is newly missing (e.g. a patch not applied before the link) would otherwise become a silent stub.
allow_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'config', f'stubs-allow-{arch}.txt')
if not os.path.exists(allow_path):
    sys.exit(f'[stubs] FAIL: no allowlist {allow_path}; refusing to auto-stub {len(missing)} symbols')
lines = [ln.split() for ln in open(allow_path) if ln.strip() and not ln.lstrip().startswith('#')]
allowed = {f[0] for f in lines if set(f[1:]) <= parts}
extra, gone = sorted(missing_set - allowed), sorted(allowed - missing_set)
if extra or gone:
    for s in extra:
        print(f'[stubs] FAIL: not allowed: {s} (referenced by {", ".join(sorted(refs.get(s, set()))[:3])})')
    for s in gone:
        print(f'[stubs] FAIL: allowed but no longer missing: {s}')
    sys.exit(f'[stubs] FAIL: stub set differs from {allow_path} (+{len(extra)} -{len(gone)})')
print(f'[stubs] allowlist ok ({len(allowed)})')
