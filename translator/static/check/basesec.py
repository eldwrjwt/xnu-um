# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# basesec.py FILE: reads only. Sections of a thin x86_64 Mach-O, the words of the data sections, and every rip-relative lea/mov/cmp that points at the
# header or at a word of a __got: how the code gets the file's own base address.
import struct, sys
b = open(sys.argv[1], 'rb').read()
n = struct.unpack_from('<I', b, 16)[0]
at, S, base = 32, [], None
for _ in range(n):
    cmd, size = struct.unpack_from('<2I', b, at)
    if cmd == 0x19:
        seg = b[at + 8:at + 24].rstrip(b'\0').decode()
        vm, _, off, fs = struct.unpack_from('<4Q', b, at + 24)
        print('segment %-14s vm %#x file %#x size %#x' % (seg, vm, off, fs))
        if off == 0 and fs:
            base = vm
        for i in range(struct.unpack_from('<I', b, at + 64)[0]):
            q = at + 72 + 80 * i
            a, z = struct.unpack_from('<2Q', b, q + 32)
            S.append((b[q:q + 16].rstrip(b'\0').decode(), seg, a, z, struct.unpack_from('<I', b, q + 48)[0]))
    at += size
for name, seg, a, z, o in S:
    print('section %s,%s vm %#x size %#x' % (seg, name, a, z))
    if seg.startswith('__DATA') and z <= 64 and name not in ('__bss', '__common'):
        print('   words', ['%#x' % w for w in struct.unpack_from('<%dQ' % (z // 8), b, o)])
print('header at %#x' % base)
for name, seg, a, z, o in S:
    if name != '__text':
        continue
    for i in range(o, o + z - 7):
        if b[i] in (0x48, 0x4c) and b[i + 1] in (0x8d, 0x8b, 0x3b, 0x39) and b[i + 2] & 0xc7 == 5:
            to = a + i - o + 7 + struct.unpack_from('<i', b, i + 3)[0]
            where = [s[0] for s in S if s[2] <= to < s[2] + s[3]]
            if to == base or where:
                print('%#x %s -> %#x %s' % (a + i - o, {0x8d: 'lea', 0x8b: 'mov', 0x3b: 'cmp', 0x39: 'cmp'}[b[i + 1]], to, where or 'HEADER'))
