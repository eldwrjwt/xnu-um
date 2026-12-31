# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# hints2.py GOOD DIR: false hints made from a good one (struct hint in help.c). DIR: must be refused; DIR2: starts that are no code.
import os, struct, sys
if sys.argv[1] == '--region':        # is it a hint about the shared cache
    sys.exit(struct.unpack_from('<I', open(sys.argv[2], 'rb').read(), 24)[0] != 1)
if sys.argv[1] == '--otherheader':
    b = bytearray(open(sys.argv[2], 'rb').read()); b[60] ^= 1; sys.stdout.buffer.write(b); sys.exit(0)
g = open(sys.argv[1], 'rb').read(); d = sys.argv[2]
F = '<8sIIIIIxxxxQQII32s'
F = '<8s5I4xQQII32s'
n = struct.calcsize(F)
magic, ver, count, psize, signs, region, slice_, off, sig, sigsize, what = struct.unpack_from(F, g)
path, starts = g[n:n + psize], g[n + psize:]
assert len(starts) == 4 * count and path.startswith(b'/') and magic == b'A64HINT\0', (len(g), n, count, psize)
def make(name, out=d, p=path, s=starts, **k):
    v = dict(magic=magic, ver=ver, count=len(s) // 4, psize=len(p), signs=signs, region=region, slice_=slice_, off=off, sig=sig, sigsize=sigsize, what=what); v.update(k)
    os.makedirs(out, exist_ok=True)
    open(out + '/' + name, 'wb').write(struct.pack(F, *(v[x] for x in ('magic', 'ver', 'count', 'psize', 'signs', 'region', 'slice_', 'off', 'sig', 'sigsize', 'what'))) + p + s)
def pad(b): return b + bytes(4 - len(b) % 4)
os.makedirs(d)
open(d + '/cut', 'wb').write(g[:-3]); open(d + '/short', 'wb').write(g[:n]); open(d + '/empty', 'wb').close(); open(d + '/long', 'wb').write(g + bytes(4)); open(d + '/huge', 'wb').write(g + bytes(1 << 20))
make('magic', magic=b'A64HINX\0'); make('version', ver=2); make('signs', signs=2); make('regionflag', region=7); make('count', count=1 << 30); make('nostarts', s=b'')
make('hash', what=bytes(32)); make('slice', slice_=slice_ + 0x4000); make('off', off=off + 0x4000); make('hugeoff', off=1 << 63); make('hugeslice', slice_=(1 << 64) - 0x4000)
make('sigplace', sig=sig + 16)
make('nopath', p=bytes(4)); make('relative', p=pad(b'g/d0')); make('unended', p=b'/g/d'); make('absent', p=pad(b'/g/absent')); make('dir', p=pad(b'/g'))
for f in ('open', 'private', 'link', 'pipe'):
    make('file' + f, p=pad(b'/o/' + f.encode()))
make('newline', p=pad(b'/o/new\nline'))    # the file is there and good: only the rule about the path refuses it
make('otherfile', p=pad(b'/g/fd' if b'd0' in path else b'/g/d0'))
make('noregion', region=1)
w = [0, 1, 2, 3, 0xffffffff, 0x7fffffff, 0x1000, 0xfff] + list(range(0, 0x4000, 7))
make('wild', d + '2', s=struct.pack('<%dI' % len(w), *w))
make('sigsize', d + '3', sigsize=0xffffffff)     # the stand-in finds the same code hash with it: then the file must be the right one
