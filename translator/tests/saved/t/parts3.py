# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# parts3.py FILE...: what the saved files (a64_saved.h version 4) are made of, in bytes, and how many entries. Read only.
import struct, sys
U = struct.Struct('<q8I8s8s')
for p in sys.argv[1:]:
    b = open(p, 'rb').read()
    magic, ver, hs, total = struct.unpack_from('<8sIIQ', b)
    assert magic == b'A64SAVE\n' and ver == 3 and total == len(b)
    ua, un, pa, pn, ra, rn, ds, code, tf, ns = struct.unpack_from('<10I', b, 56)
    kinds, t = {}, dict(slots=0, sums=0, blocks=0, faults=0, uses=0, code=0, round=0)
    blockcode = tot_rec = 0
    for i in range(un):
        page, c, cs, r, rs, pc, nb, sl, nsl, s, _ = U.unpack_from(b, hs + ua + i * U.size)
        np, nf, nt, _ = struct.unpack_from('<4I', b, r)
        at = r + 16
        for k in range(nsl):
            kd, = struct.unpack_from('<I', b, at + 16 * k); kinds[kd] = kinds.get(kd, 0) + 1
        bl = at + 16 * nsl + 40 * np
        for k in range(nb):
            co, z, cold, cz, g = struct.unpack_from('<5I', b, bl + 20 * k); blockcode += z + cz
        t['slots'] += 16 * nsl; t['sums'] += 40 * np; t['blocks'] += 20 * nb; t['faults'] += 8 * nf; t['uses'] += 4 * nt; t['code'] += cs
        t['round'] += rs - 16 - 16 * nsl - 40 * np - 20 * nb - 8 * nf - 4 * nt
        tot_rec += rs
    print(p.split('/')[-1][:8], 'file', len(b), 'units', un, 'blocks', pn, 'code', code, 'in blocks', blockcode, 'table_from', tf, 'slots', ns, 'table', 8 * ns, 'slot kinds (guest,func,object,handler,link)', [kinds.get(k, 0) for k in range(5)], t, 'directory', ds)
