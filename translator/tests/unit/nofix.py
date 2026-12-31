# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# nofix.py FILE...: thin 64-bit Mach-O files that nobody relocates (they stand in the dynamic linker's place). Exit 1 if one holds a pointer to be fixed, or if that can not be told.
import struct
import sys
bad = 0
for f in sys.argv[1:]:
    d = open(f, 'rb').read()
    assert struct.unpack_from('<I', d)[0] == 0xfeedfacf, f
    ncmds, at, seen, pages, segs = struct.unpack_from('<I', d, 16)[0], 32, 0, 0, []
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', d, at)
        if cmd == 0x80000034:                                   # LC_DYLD_CHAINED_FIXUPS
            off = struct.unpack_from('<I', d, at + 8)[0]
            seen += 1
            starts = off + struct.unpack_from('<I', d, off + 4)[0]
            for i in range(struct.unpack_from('<I', d, starts)[0]):
                o = struct.unpack_from('<I', d, starts + 4 + 4 * i)[0]
                if o:                                           # dyld_chained_starts_in_segment: pages without a pointer say 0xffff
                    n = struct.unpack_from('<H', d, starts + o + 20)[0]
                    pages += sum(p != 0xffff for p in struct.unpack_from('<%dH' % n, d, starts + o + 22))
        elif cmd & 0x7fffffff == 0x22:                          # LC_DYLD_INFO: rebase and bind sizes
            seen += 1
            pages += sum(1 for k in (12, 20, 28, 36) if struct.unpack_from('<I', d, at + k)[0])
        elif cmd == 0x19:
            for s in range(struct.unpack_from('<I', d, at + 64)[0]):
                t = struct.unpack_from('<16s16s', d, at + 72 + 80 * s)
                name, seg = (x.rstrip(b'\0').decode() for x in t)
                if seg != '__TEXT' and name in ('__const', '__got', '__data', '__auth_got'):
                    segs.append(seg + ',' + name)
        at += size
    ok = not pages and not segs
    bad |= not ok
    print('%s: %s (%d fixup tables, %d pages with pointers, sections: %s)' % (f, 'no pointer to fix' if ok else 'HAS POINTERS TO FIX', seen, pages, ' '.join(segs) or 'none'))
sys.exit(bad)
