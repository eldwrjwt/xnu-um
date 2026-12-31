#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# gpu agent (F1 step 1, DISPLAYPIPE.md section 10): generate C++ declarations of IOAcceleratorFamily2 base classes
# from the macOS 26 x86_64 kernel collections, so a vendor subclass gets the family's exact vtable layout.
#
#   iaf2_gen.py SYSTEM_KC BOOT_KC OUT_HEADER [CLASS...]
#
# Static read only (no Apple code is copied or executed). Per class, from the KC:
#   - vtable slot order and mangled names (__ZTV<class>, chained-fixup targets named by the KCs' symbol tables);
#   - the superclass and instance size, from <class>::MetaClass::MetaClass() (OSMetaClass(name, super, size));
#   - names for pure-virtual slots, from the override at the same slot in Apple's AppleParavirtGPU (a vendor
#     driver of the same family). Pure slots without such an override get a placeholder name.
# Only the slots a class adds over its superclass are declared. Inherited slots come from the superclass's
# declaration (an anchor class from the public headers: OSObject, IOService, IOAccelerator, ...).
# The return types are not in mangled names. They default to `iaf2_ret_t` (64-bit, returned in rax), and the
# RET table below overrides them where the type is known. Mangling and slot layout do not depend on them.
# The layout is checked when compiled: static_assert(sizeof(C) == KC instance size). It is checked when linked:
# the host loader patches our vtables against the KC parents and reports `vtables N (errors 0)`.
import mmap, re, struct, subprocess, sys

import os
# IAF2_FAMILY: another family kext in the System KC (e.g. com.apple.AppleGraphicsDeviceControl for AGDC);
# IAF2_KC=boot: the family is in the boot KC instead (e.g. com.apple.iokit.IOSurface)
FAMILY = os.environ.get('IAF2_FAMILY', 'com.apple.iokit.IOAcceleratorFamily2')
REFERENCE = 'com.apple.driver.AppleParavirtGPU'
# Superclasses we take from public headers (XNU IOKit/libkern and vendored IOGraphics): stop the chain there.
ANCHORS = {'OSObject': 'libkern/c++/OSObject.h', 'IOService': 'IOKit/IOService.h',
           'IOUserClient': 'IOKit/IOUserClient.h', 'IOAccelerator': 'IOKit/graphics/IOAccelerator.h',
           'IOEventSource': 'IOKit/IOEventSource.h', 'IOMemoryDescriptor': 'IOKit/IOMemoryDescriptor.h'}
DEFAULT = ['IOGraphicsAccelerator2', 'IOAccelEventMachineFast2', 'IOAccelDisplayMachine', 'IOAccelDisplayPipe',
           'IOAccelResource2', 'IOAccelMemoryMap', 'IOAccelVidMemory', 'IOAccelSysMemory', 'IOAccel2DContext2',
           'IOAccelEventFence', 'IOAccelTask', 'IOAccelShared2', 'IOAccelSharedUserClient2']
# Return types where we know them (from the family's call sites and Apple's paravirt overrides).
RET = {
    'IOGraphicsAccelerator2::configureDevice': 'bool',
    'IOGraphicsAccelerator2::newEventMachine': 'IOAccelEventMachine2 *',
    'IOGraphicsAccelerator2::newDisplayMachine': 'IOAccelDisplayMachine *',
    'IOGraphicsAccelerator2::newDisplayPipe': 'IOAccelDisplayPipe *',
    'IOGraphicsAccelerator2::newSysMemory': 'IOAccelSysMemory *',
    'IOGraphicsAccelerator2::newVidMemory': 'IOAccelVidMemory *',
    'IOGraphicsAccelerator2::newResource': 'IOAccelResource2 *',
    'IOGraphicsAccelerator2::newMemoryMap': 'IOAccelMemoryMap *',
    'IOGraphicsAccelerator2::new2DContext': 'IOAccel2DContext2 *',
    'IOGraphicsAccelerator2::newShared': 'IOAccelShared2 *',
    'IOGraphicsAccelerator2::newSharedUserClient': 'IOAccelSharedUserClient2 *',
    'IOGraphicsAccelerator2::createUserGPUTask': 'IOAccelTask *',
    'IOGraphicsAccelerator2::createKernelGPUTask': 'IOAccelTask *',
}
# Return types of IOService/OSObject methods a family class may override (anchor slots, section 1b of main)
ANCHOR_RET = {'start': 'bool', 'stop': 'void', 'free': 'void', 'init': 'bool', 'getWorkLoop': 'IOWorkLoop *',
              'newUserClient': 'IOReturn', 'message': 'IOReturn', 'setProperties': 'IOReturn',
              'terminate': 'bool', 'willTerminate': 'bool', 'didTerminate': 'bool', 'requestTerminate': 'bool',
              'setPowerState': 'IOReturn', 'serializeProperties': 'bool', 'handleOpen': 'bool', 'handleClose': 'void',
              'handleIsOpen': 'bool', 'retain': 'void', 'release': 'void', 'taggedRetain': 'void',
              'taggedRelease': 'void', 'getRetainCount': 'int', 'clientClose': 'IOReturn', 'clientDied': 'IOReturn',
              'externalMethod': 'IOReturn', 'clientMemoryForType': 'IOReturn', 'registerNotificationPort': 'IOReturn',
              'callPlatformFunction': 'IOReturn', 'setProperty': 'bool', 'getProperty': 'OSObject *',
              'attach': 'bool', 'detach': 'void', 'checkForWork': 'bool', 'enable': 'void', 'disable': 'void',
              'setWorkLoop': 'void', 'requestProbe': 'IOReturn', 'probe': 'IOService *'}
# names that the xnu headers define as typedefs: include their header instead of forward-declaring a class
TYPEDEFS = {'IOReportChannelList': 'IOKit/IOReportTypes.h'}
BUILTIN = {'void', 'bool', 'char', 'short', 'int', 'long', 'unsigned', 'signed', 'float', 'double', 'const',
           'volatile', 'wchar_t', '__int128'}


def lcs(d, off):
    ncmds = struct.unpack_from('<I', d, off + 16)[0]
    p = off + 32
    for _ in range(ncmds):
        cmd, csz = struct.unpack_from('<II', d, p)
        yield cmd, p
        p += csz


def cstr(d, o):
    return d[o:d.find(b'\0', o)].decode(errors='replace')


class KC:
    def __init__(self, path):
        self.f = open(path, 'rb')
        self.d = mmap.mmap(self.f.fileno(), 0, access=mmap.ACCESS_READ)
        self.ents, self.names, self.base, self.local = {}, {}, None, set()
        d = self.d
        for cmd, p in lcs(d, 0):
            if cmd == 0x19 and self.base is None:
                self.base = struct.unpack_from('<Q', d, p + 24)[0]
            if cmd != 0x80000035:
                continue
            fo, nameoff = struct.unpack_from('<QI', d, p + 16)
            segs, syms = [], {}
            for c2, q in lcs(d, fo):
                if c2 == 0x19:
                    vmaddr, vmsize, fileoff = struct.unpack_from('<QQQ', d, q + 24)
                    segs.append((vmaddr, vmsize, fileoff))
                elif c2 == 0x2:
                    symoff, nsyms, stroff, _ = struct.unpack_from('<IIII', d, q + 8)
                    for i in range(nsyms):
                        nx, ty, _, _, val = struct.unpack_from('<IBBHQ', d, symoff + 16 * i)
                        if val:
                            nm = cstr(d, stroff + nx)
                            syms[nm] = val
                            self.names.setdefault(val, nm)
                            if not ty & 1:   # not N_EXT: a loader that links by exported name cannot bind it
                                self.local.add(nm)
            self.ents[cstr(d, p + nameoff)] = (segs, syms)
        self.lowest = min([self.base] + [s[0] for e in self.ents.values() for s in e[0] if s[0]])

    def off(self, bid, va):
        return next(s[2] + va - s[0] for s in self.ents[bid][0] if s[0] <= va < s[0] + s[1])


def main():
    sysk, bootk = KC(sys.argv[1]), KC(sys.argv[2])
    fk = bootk if os.environ.get('IAF2_KC') == 'boot' else sysk   # the KC holding FAMILY (IOSurface: boot KC)
    out = sys.argv[3]
    want = sys.argv[4:] or DEFAULT
    levels = {0: (bootk.lowest, bootk.names), 1: (sysk.base, sysk.names)}

    def target(v):
        tgt, lvl = v & 0x3fffffff, (v >> 30) & 3
        b, nm = levels[lvl]
        return nm.get(b + tgt, '?')

    def vtable(bid, cls):
        segs, syms = fk.ents[bid]
        va = syms.get('__ZTV%d%s' % (len(cls), cls))
        if va is None:
            return None
        o, slots = fk.off(bid, va), []
        for i in range(2, 2000):
            v = struct.unpack_from('<Q', fk.d, o + 8 * i)[0]
            if v == 0:
                break
            slots.append(target(v))
        return slots

    def anchor_slots(cls):   # vtable length of a header-declared class: from any KC entry that has its vtable
        for k in (bootk, sysk):
            for bid, (segs, syms) in k.ents.items():
                va = syms.get('__ZTV%d%s' % (len(cls), cls))
                if va is None:
                    continue
                o = next(s[2] + va - s[0] for s in segs if s[0] <= va < s[0] + s[1])
                n = 0
                while struct.unpack_from('<Q', k.d, o + 8 * (2 + n))[0]:
                    n += 1
                return n
        sys.exit('no vtable for anchor ' + cls)

    def meta(cls, bid=FAMILY):   # (superclass name, instance size) from MetaClass::MetaClass()
        segs, syms = fk.ents[bid]
        for ctor in ('__ZN%d%s9MetaClassC2Ev', '__ZN%d%s9MetaClassC1Ev'):
            va = syms.get(ctor % (len(cls), cls))
            if va is not None:
                break
        else:
            sys.exit('no metaclass ctor for ' + cls)
        o = fk.off(bid, va)
        code = fk.d[o:o + 64]
        sup = size = None
        i = 0
        while i < len(code) - 7:
            if sup is None and code[i:i + 3] in (b'\x48\x8b\x15', b'\x48\x8d\x15'):   # mov/lea rdx, [rip+rel32]
                ref = va + i + 7 + struct.unpack_from('<i', code, i + 3)[0]
                if code[i + 1] == 0x8b:   # through a GOT slot
                    name = target(struct.unpack_from('<Q', fk.d, fk.off(bid, ref))[0])
                else:
                    name = fk.names.get(ref, '?')
                m = re.match(r'__ZN(\d+)(\w+?)10gMetaClassE$', name)
                sup = m.group(2)[:int(m.group(1))] if m else name
                i += 7
                continue
            if sup is not None and code[i] == 0xb9:   # mov ecx, imm32 (the instance size)
                size = struct.unpack_from('<I', code, i + 1)[0]
                break
            i += 1
        if sup is None or size is None:
            sys.exit('cannot decode the metaclass ctor of ' + cls)
        return sup, size

    # every class with a vtable in the family and in the reference driver: vtable and superclass, so pure slots
    # can be named from the nearest descendant that overrides them
    allvt, parent = {}, {}
    for bid in (FAMILY, REFERENCE):
        if bid not in fk.ents:   # no reference driver in that KC
            continue
        for nm in fk.ents[bid][1]:
            m = re.match(r'__ZTV(\d+)([A-Za-z]\w*)$', nm)
            if not m or len(m.group(2)) != int(m.group(1)):
                continue
            c = m.group(2)
            ctor = fk.ents[bid][1]
            if '__ZN%d%s9MetaClassC2Ev' % (len(c), c) not in ctor and '__ZN%d%s9MetaClassC1Ev' % (len(c), c) not in ctor:
                continue
            allvt[c] = vtable(bid, c)
            parent[c] = meta(c, bid)[0]

    def descendants(cls):
        out, todo = [], [cls]
        while todo:
            c = todo.pop(0)
            kids = sorted(k for k, p in parent.items() if p == c)
            out += kids
            todo += kids
        return out

    def demangle(names):
        r = subprocess.run(['c++filt', '-_'], input='\n'.join(names), capture_output=True, text=True, check=True)
        return r.stdout.split('\n')

    # resolve the chains: wanted classes plus their non-anchor ancestors, parents first
    info, order = {}, []

    def visit(cls):
        if cls in info or cls in ANCHORS:
            return
        sup, size = meta(cls)
        info[cls] = {'super': sup, 'size': size}
        visit(sup)
        if sup not in ANCHORS and sup not in info:
            sys.exit('superclass %s of %s is neither an anchor nor in the family' % (sup, cls))
        order.append(cls)

    for c in want:
        visit(c)

    def parse(d, n):
        m = re.match(r'^(?:\w+::)*?(\w+)::(~?\w+)\((.*)\)( const)?$', d)
        if not m:
            sys.exit('cannot parse %s (%s)' % (d, n))
        args = m.group(3)
        for t in re.findall(r'[A-Za-z_][\w:]*', args):
            if t not in BUILTIN:
                fwd.add(t)
        return m.group(2), ('' if args == 'void' else args), (m.group(4) or '')

    # per class: slot -> (method, args, const, ret) as declared, and the set of slots still pure
    sig, pureset = {}, {}
    fwd, body, report = set(), [], []
    for cls in order:
        sup = info[cls]['super']
        slots = vtable(FAMILY, cls)
        nsup = len(vtable(FAMILY, sup)) if sup in info else anchor_slots(sup)
        new = slots[nsup:]
        psig = dict(sig.get(sup, {}))
        ppure = set(pureset.get(sup, set()))
        desc = [allvt[c] for c in descendants(cls) if allvt.get(c)]
        decls, npure, nover = [], 0, 0
        # 1. inherited slots that the superclass declares pure and this class implements: declare the override
        overs = [j for j in sorted(ppure) if 'pure_virtual' not in slots[j]]
        for j, d in zip(overs, demangle([slots[j] for j in overs])):
            meth, args, const, ret = psig[j]
            decls.append('    virtual %s %s(%s)%s APPLE_KEXT_OVERRIDE;   // slot %d, implemented here'
                         % (ret, meth, args, const, j + 2))
            ppure.discard(j)
            nover += 1
        # 1b. inherited non-pure slots this class overrides (its own symbol at the slot): declare them too, so that a
        #     qualified call from a subclass (Base::init(...)) binds to this class's implementation, not the parent's.
        #     Family slots take the parent's declared signature; anchor (IOService/OSObject) slots take a known return
        #     type by method name, and are listed as a comment when the type is not known.
        psl = vtable(FAMILY, sup) if sup in info else None
        cand = [j for j in range(nsup) if j not in overs and 'pure_virtual' not in slots[j] and slots[j] != '?'
                and (psl is None or j >= len(psl) or slots[j] != psl[j])]
        for j, d in zip(cand, demangle([slots[j] for j in cand])):
            m = re.match(r'^(?:\w+::)*?(\w+)::(~?\w+)\((.*)\)( const)?$', d)
            if not m or m.group(1) != cls or m.group(2).startswith('~'):
                continue
            if j in psig:
                meth, args, const, ret = psig[j]
            else:
                meth, args, const = parse(d, slots[j])
                ret = ANCHOR_RET.get(meth)
                if ret is None:
                    decls.append('    // slot %d overrides %s (return type unknown, not declared)' % (j + 2, d))
                    continue
            decls.append('    virtual %s %s(%s)%s APPLE_KEXT_OVERRIDE;   // slot %d, overridden here'
                         % (ret, meth, args, const, j + 2))
        # 2. new slots; pure ones are named from the nearest descendant (family, then AppleParavirtGPU) overriding them
        names = []
        for i, s0 in enumerate(new):
            slot = nsup + i
            if 'pure_virtual' in s0:
                cand = [r[slot] for r in desc if len(r) > slot and 'pure_virtual' not in r[slot] and r[slot] != '?']
                names.append((cand[0] if cand else None, True))
            else:
                names.append((s0, False))
        dem = iter(demangle([n for n, _ in names if n]))
        nunnamed = 0
        for i, (n, p) in enumerate(names):
            slot = nsup + i
            if n is None:
                decls.append('    virtual iaf2_ret_t _iaf2_unnamed_slot%d() = 0;   // slot %d, pure, no override found'
                             % (slot + 2, slot + 2))
                psig[slot] = ('_iaf2_unnamed_slot%d' % (slot + 2), '', '', 'iaf2_ret_t')
                ppure.add(slot)
                npure += 1
                nunnamed += 1
                continue
            meth, args, const = parse(next(dem), n)
            if meth.startswith('~'):
                sys.exit('destructor in new slots of ' + cls)
            ret = RET.get('%s::%s' % (cls, meth), 'iaf2_ret_t')
            decls.append('    virtual %s %s(%s)%s%s   // slot %d%s%s' % (ret, meth, args, const, ' = 0;' if p else ';',
                                                                       slot + 2, ', pure' if p else '',
                                                                       ', KC-local symbol' if n in fk.local and not p else ''))
            psig[slot] = (meth, args, const, ret)
            if p:
                ppure.add(slot)
                npure += 1
        sig[cls], pureset[cls] = psig, ppure
        size = info[cls]['size']
        body.append('class %s : public %s\n{\n    OSDeclareAbstractStructors(%s)\npublic:' % (cls, sup, cls))
        body.extend(decls)
        body.append('protected:\n    uint8_t _iaf2_body[0x%x - sizeof(%s)];   // family-private members\n};' % (size, sup))
        body.append('static_assert(sizeof(%s) == 0x%x, "%s instance size (KC metaclass)");\n' % (cls, size, cls))
        nlocal = sum(1 for x in slots if x in fk.local)   # inherited by a subclass that does not override them
        report.append('%-26s : %-22s size 0x%-5x slots %3d new %3d new-pure %2d unnamed %d implements %2d still-pure %2d local %2d'
                      % (cls, sup, size, len(slots), len(new), npure, nunnamed, nover, len(ppure), nlocal))
    for v in RET.values():
        for t in re.findall(r'[A-Za-z_]\w*', v):
            if t not in BUILTIN:
                fwd.add(t)

    fwd = (fwd | set(order)) - set(ANCHORS)   # all family classes too: a signature may name a class defined later
    tdinc = sorted({TYPEDEFS[t] for t in fwd if t in TYPEDEFS})
    fwd -= set(TYPEDEFS)
    hdr = ['// SPDX-License-Identifier: BSD-2-Clause-Patent',
           '// GENERATED by drivers/UMGPU/tools/iaf2_gen.py from the macOS 26 x86_64 kernel collections. Do not edit.',
           '// IOAcceleratorFamily2 base-class declarations: vtable slot order and mangled names as in the KC,',
           '// private members as opaque padding of the KC instance size. Return types default to iaf2_ret_t.',
           '#pragma once',
           '#include <stdint.h>']
    hdr += ['#include <%s>' % h for h in sorted(set(ANCHORS.values()) | set(tdinc))]
    hdr += ['', 'typedef uint64_t iaf2_ret_t;', '']
    for t in sorted(fwd):
        if '::' in t:
            hdr.append('// nested type used in a signature: %s (declare before use)' % t)
        elif t[0].islower():
            hdr.append('struct %s;' % t)
        else:
            hdr.append('class %s;' % t)
    hdr += [''] + body
    open(out + '.tmp', 'w').write('\n'.join(hdr) + '\n')
    os.replace(out + '.tmp', out)
    print('\n'.join(report))


if __name__ == '__main__':
    main()
