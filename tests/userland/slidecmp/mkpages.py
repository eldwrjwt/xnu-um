#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# mkpages.py OUTDIR CACHEDIR TABLE: the host half of slidecmp (P-PERF5 b strict, test 2). For each run in an
# um-slidegen dir's MANIFEST: slid VA (the mapping's unslid address from the cache header + the slide), page count,
# a label, and slidecmp's 64-bit hash of every 4 KiB page of the run file. The cache files are untrusted input:
# offsets are bounds-checked. Format: "SGPAGES1", le64 nruns, then per run le64 va, le64 npages, char label[32]
# (NUL-padded), le64 hash[npages].
import os
import struct
import sys

PG = 4096
M64 = (1 << 64) - 1


def page_hash(b):
    h = 0xcbf29ce484222325
    for (w,) in struct.iter_unpack('<Q', b):
        h = ((h ^ w) * 0x100000001b3) & M64
    return h


def main():
    out, cdir, table = sys.argv[1], sys.argv[2], sys.argv[3]
    runs = []
    with open(os.path.join(out, 'MANIFEST')) as m:
        for l in m:
            if l.startswith('#') or not l.strip():
                continue
            sha, name, fname, uuid, mi, foff, size, slide = l.split()
            foff, size, slide, idx = int(foff, 16), int(size, 16), int(slide, 16), int(mi[1:])
            path = os.path.join(cdir, os.path.basename(fname))
            fsz = os.path.getsize(path)
            with open(path, 'rb') as f:
                h = f.read(0x200)
                mwoff, mwcnt = struct.unpack_from('<II', h, 0x138)
                if not (0x140 <= mwoff and idx < mwcnt <= 16 and mwoff + (idx + 1) * 56 <= fsz):
                    raise ValueError('mapping table of %s' % fname)
                f.seek(mwoff + idx * 56)
                addr, msize, mfoff = struct.unpack('<QQQ', f.read(24))
            if (msize, mfoff) != (size, foff) or size % PG:
                raise ValueError('MANIFEST run %s %s does not match the cache header' % (fname, mi))
            with open(os.path.join(out, os.path.basename(name)), 'rb') as g:
                data = g.read()
            if len(data) != size:
                raise ValueError('run file size %s' % name)
            hs = [page_hash(data[i:i + PG]) for i in range(0, size, PG)]
            label = ('%s:%s' % (fname.replace('dyld_shared_cache_', ''), mi)).encode()[:31]
            runs.append((addr + slide, len(hs), label, hs))
            print('%s va %#x pages %d' % (label.decode(), addr + slide, len(hs)))
    tmp = table + '.tmp'
    with open(tmp, 'wb') as t:
        t.write(b'SGPAGES1' + struct.pack('<Q', len(runs)))
        for va, n, label, hs in runs:
            t.write(struct.pack('<QQ', va, n) + label.ljust(32, b'\0'))
            t.write(struct.pack('<%dQ' % n, *hs))
    os.replace(tmp, table)
    print('table %s: %d runs, %d pages' % (table, len(runs), sum(r[1] for r in runs)))


main()
