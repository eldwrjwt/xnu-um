#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile an out-of-tree kernel source with the exact flags XNU used for one of its own objects.

Usage: um-cc.py <xnu objdir> <source> <output.o> [extra flags...]

The component (osfmk default) is taken from a line `UM-COMPONENT: <bsd|osfmk|iokit|libkern|pexpert|security>`
in the first 40 lines of the source (`kext`: built like an out-of-tree kext against Kernel.framework). Optional `UM-CFLAGS: <flags>` lines there add flags after XNU's (relative
`-I<dir>` is resolved against the source's directory). C uses the record of a C object of that component, .cpp of a C++ object,
.s/.S of an assembly object. Include paths of XNU's EXPORT_HDRS and the component's private headers come with it.
Adds -I<xnu-um>/include and -I<source dir>, and -DXNU_UM=1 (test builds, UM_TESTS=1: also -DXNU_UM_TESTS=1).
Incremental: skips the compile when <output.o>.stamp (written after a successful compile) still matches: sha256 of
the command line, the toolchain identity, this script and the *content* of the source and of every header in the
depfile. mtimes are never trusted for freshness (a concurrent edit or an mtime tie cannot leave a stale object).
Concurrency: a per-object flock (<output.o>.lock) serializes check+compile; the object and depfile are written to
temporaries and renamed into place; no stamp is written when an input changed while it was compiling. UM_CC_FORCE=1
forces a compile.
"""
import fcntl
import hashlib
import json
import os
import re
import shlex
import subprocess
import sys
import time
from pathlib import Path

objdir, src, out = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
extra = sys.argv[4:]
R = Path(__file__).resolve().parents[2]
head = '\n'.join(src.read_text(errors='replace').splitlines()[:40])
m = re.search(r'UM-COMPONENT:\s*(\w+)', head)
comp = os.environ.get('UM_CC_COMPONENT') or (m.group(1) if m else 'osfmk')   # env: for sources we must not edit
ucflags = []
for line in re.findall(r'UM-CFLAGS:\s*(.*)', head):
    for f in shlex.split(line.split('*/')[0]):
        if f.startswith('-I') and len(f) > 2 and not os.path.isabs(f[2:]):
            f = '-I' + str((src.parent / f[2:]).resolve())
        ucflags.append(f)
ext = src.suffix
REF = {
    ('osfmk', 'c'): 'osfmk/DEVELOPMENT/startup.o', ('osfmk', 'cpp'): None, ('osfmk', 's'): 'osfmk/DEVELOPMENT/bzero.o',
    ('bsd', 'c'): 'bsd/DEVELOPMENT/kern_exit.o', ('iokit', 'cpp'): 'iokit/DEVELOPMENT/IOService.cpo',
    ('iokit', 'c'): 'iokit/DEVELOPMENT/IOLibC.o' if False else 'iokit/DEVELOPMENT/IOService.cpo',
    ('libkern', 'c'): 'libkern/DEVELOPMENT/OSDebug.cpo', ('libkern', 'cpp'): 'libkern/DEVELOPMENT/OSObject.cpo',
    ('pexpert', 'c'): 'pexpert/DEVELOPMENT/pe_init.o', ('security', 'c'): 'security/DEVELOPMENT/mac_base.o',
    ('kext', 'c'): 'bsd/DEVELOPMENT/kern_exit.o',
}
kind = 'cpp' if ext in ('.cpp', '.cc') else ('s' if ext in ('.s', '.S') else 'c')
ref = REF.get((comp, kind)) or REF.get((comp, 'c'))
if kind == 'cpp' and ref and not ref.endswith('.cpo'):
    ref = 'libkern/DEVELOPMENT/OSObject.cpo'
rec = json.loads((objdir / (ref + '.json')).read_text().strip().rstrip(','))
args = rec['arguments']
new, skip = [], False
for i, a in enumerate(args):
    if skip:
        skip = False
        continue
    if a == '-o':
        skip = True
        continue
    if a == rec['file'] or a.endswith(('.c', '.cpp', '.s')) and os.path.basename(a) == os.path.basename(rec['file']):
        continue
    if a in ('-MD', '-MMD'):
        continue
    if a in ('-MF', '-MT', '-MJ', '-x'):
        skip = True
        continue
    if a.startswith(('-MJ', '-MF')):
        continue
    if a.startswith('-x') and len(a) > 2:
        continue
    new.append(a)
if comp == 'kext':
    # Built like an out-of-tree kext: XNU's code-generation flags (target, -mkernel, -O, ...) but none of its
    # defines or internal include paths; headers come from the exported Kernel.framework (Headers, PrivateHeaders)
    # with KERNEL/KERNEL_PRIVATE, plus <TargetConditionals.h>/<Availability*.h> from the fakeroot SDK, as for a
    # kext built against the SDK.
    kept, skip = [], False
    for a in new:
        if skip:
            skip = False
            continue
        if a in ('-D', '-U', '-I', '-include', '-imacros', '-iquote', '-isystem', '-idirafter'):
            skip = True
            continue
        if a.startswith(('-D', '-U', '-I', '-iquote', '-isystem', '-idirafter')):
            continue
        kept.append(a)
    # the exported i386/proc_reg.h includes the machine layer's um_proc_reg.h (patches/um/x86-proc-reg-paravirt.patch)
    for i in range(1, len(new)):
        if new[i - 1] == '-I' and '/machine/um/' in new[i]:
            kept += ['-I', new[i]]
    fake = Path(os.environ.get('FAKEROOT') or (objdir.parent.parent / 'fakeroot'))
    kf = fake / 'System/Library/Frameworks/Kernel.framework/Versions/A'
    # the kext's own HEADER_SEARCH_PATHS (UM-CFLAGS) come before the SDK's, as in Xcode
    new = kept + ucflags + ['-DKERNEL=1', '-DKERNEL_PRIVATE=1', '-DAPPLE', '-D__MACHO__=1',
                  '-Wno-framework-include-private-from-public',
                  '-I', str(kf / 'PrivateHeaders'), '-I', str(kf / 'Headers'),
                  '-idirafter', str(fake / 'usr/include')]
    ucflags = []
dep = Path(str(out) + '.d')
stamp = Path(str(out) + '.stamp')
lang = {'c': 'c', 'cpp': 'c++', 's': 'assembler-with-cpp'}[kind]
cwd = rec.get('directory') or '.'   # the compiler runs there: depfile paths are relative to it
tmp_o, tmp_d = Path(f'{out}.tmp{os.getpid()}'), Path(f'{dep}.tmp{os.getpid()}')


def command(o, d):
    return [new[0], '-x', lang, str(src), '-o', str(o)] + new[1:] + ['-I', str(R / 'include'), '-I', str(src.parent),
                                                                    '-DXNU_UM=1', '-Wno-error',
                                                                    *(['-DXNU_UM_TESTS=1'] if os.environ.get('UM_TESTS') == '1' else []),
                                                                    '-MD', '-MF', str(d)] + ucflags + extra


def toolchain_id():
    """The compile record's argv[0] is the CLT wrapper, which execs $CROSS_CLANG: identify what it will run."""
    ident = {k: os.environ.get(k, '') for k in ('CROSS_CLANG', 'DARWIN_TRIPLE', 'CROSS_EXTRA_FLAGS',
                                                  'XNU_CLANG_DROP_FLAGS', 'CCC_OVERRIDE_OPTIONS')}
    for k, p in (('wrapper', new[0]), ('clang', ident['CROSS_CLANG'])):
        try:
            st = os.stat(os.path.realpath(os.path.join(cwd, p)))
            ident[k] = f'{os.path.realpath(os.path.join(cwd, p))}:{st.st_size}:{st.st_mtime_ns}'
        except OSError:
            ident[k] = p
    return ident


def file_sha(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def inputs(depfile):
    deps = depfile.read_text().replace('\\\n', ' ').split(':', 1)[-1].split()
    names = [str(src), str(objdir / (ref + '.json')), __file__] + deps
    return sorted({os.path.normpath(os.path.join(cwd, d)) for d in names})


def key():
    return hashlib.sha256(json.dumps([command(out, dep), toolchain_id()]).encode()).hexdigest()


def up_to_date():
    if os.environ.get('UM_CC_FORCE') == '1' or not (out.exists() and dep.exists() and stamp.exists()):
        return False
    try:
        st = json.loads(stamp.read_text())
        if st.get('key') != key():
            return False
        files = inputs(dep)
        if sorted(st['files']) != files:
            return False
        return all(file_sha(f) == st['files'][f] for f in files)
    except (OSError, ValueError, KeyError):
        return False


lock = open(f'{out}.lock', 'a')
fcntl.flock(lock, fcntl.LOCK_EX)      # released at exit
if up_to_date():
    print(f'um-cc: up to date: {out}')
    sys.exit(0)
stamp.unlink(missing_ok=True)
t0 = time.time_ns()
r = subprocess.run(command(tmp_o, tmp_d), cwd=cwd)
if r.returncode != 0:
    tmp_o.unlink(missing_ok=True)
    tmp_d.unlink(missing_ok=True)
    sys.exit(r.returncode)
files = inputs(tmp_d)
os.replace(tmp_d, dep)
os.replace(tmp_o, out)
# an input written after the compile started may or may not be in the object: leave no stamp (next run recompiles)
changed = [f for f in files if os.stat(f).st_mtime_ns >= t0 - 1_000_000_000]
if changed:
    print(f'um-cc: {changed[0]} changed during the compile; not stamping {out}')
else:
    stamp.write_text(json.dumps({'key': key(), 'files': {f: file_sha(f) for f in files}}))
sys.exit(0)
