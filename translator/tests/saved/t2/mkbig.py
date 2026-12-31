# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# mkbig.py OUT: the stand-in for a large shared cache: 60 stretches of 4 MiB, in each 40 pages of 16 KiB, in each 126 blocks. 302,400 blocks.
# Each function adds 125 to x0. The last page of a stretch goes on in the last page of the next one instead of coming back.
import struct,sys
N,P=60,40
with open(sys.argv[1],'wb') as f:
    f.truncate(N*0x400000)
    f.write(b'dyld_v1   arm64\0')
    for s in range(N):
        for p in range(P):
            w=[0xd2800009|(s*64+p)<<5]                 # movz x9, #number: no two pages are the same
            w+=[0x91000400,0xb7f80020|0]*125             # add x0, x0, #1; tbnz x0, #63, +4
            at=s*0x400000+0x10000+p*0x18000
            if p==P-1 and s<N-1: w.append(0x14000000|((0x400000-4*len(w))//4&0x3ffffff))   # b to the start of the same page of the next stretch
            else: w.append(0xd65f03c0)
            f.seek(at); f.write(struct.pack('<%dI'%len(w),*w))
