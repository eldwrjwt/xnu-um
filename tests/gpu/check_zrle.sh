#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# check-zrle: test_vnc serves a still synthetic screen (gradient, noise, 2-colour text, flat areas); vnc_client.py
# decodes it as Hextile and as ZRLE at 32 and 16 bpp and the pictures must be identical; ZRLE must be smaller.
# Then a German-layout client types '/@ä€=' and the HID usages that reach input0 must be the US-layout ones.
# Last, a client disconnects while holding 'x': input0 must get exactly one reset after the key-down (no stuck key).
# usage: check_zrle.sh OUT   (OUT has test_vnc)
OUT=$1; T=$(dirname "$0"); C=$T/vnc_client.py
D=$(mktemp -d "$OUT/zrle.XXXXXX")
"$OUT/test_vnc" "$OUT/out-vnc" 20 still > "$D/serve.txt" 2>&1 &
sleep 2
S=$(sed -n 's/^serving \(.*\) for .*/\1/p' "$D/serve.txt")
[ -S "$S" ] || { echo "FAIL: no socket"; exit 1; }
for e in hextile zrle; do for f in 32 16; do
	python3 -I "$C" "$S" --quiet --enc $e --format $f png:"$D/$e$f.png" > "$D/$e$f.txt" || { echo "FAIL: client $e $f"; exit 1; }
done; done
python3 -I "$C" "$S" --quiet --kbd de type:'/@\u00e4\u20ac=' > /dev/null
python3 -I "$C" "$S" --quiet keydown:x wait:0.3 > /dev/null
wait
python3 -I - "$D" <<'PY'
import re, sys, zlib, struct
d = sys.argv[1]
def px(p):
    b = open(p, 'rb').read(); i = 8; z = b''
    while i < len(b):
        n, t = struct.unpack('>I4s', b[i:i + 8]); z += b[i + 8:i + 8 + n] if t == b'IDAT' else b''; i += 12 + n
    return zlib.decompress(z)
def first(e, f):
    return int(re.search(r'first frame: \S+ in \d+ ms, (\d+) bytes', open('%s/%s%s.txt' % (d, e, f)).read()).group(1))
bad = 0
for f in ('32', '16'):
    same = px('%s/hextile%s.png' % (d, f)) == px('%s/zrle%s.png' % (d, f))
    h, z = first('hextile', f), first('zrle', f)
    print('%s bpp: ZRLE picture %s Hextile; full frame %d -> %d bytes (%.1fx)' % (f, '==' if same else '!=', h, z, h / z))
    bad += (not same) + (z >= h)
lines = [l.split() for l in open('%s/serve.txt' % d) if l.startswith(('key ', 'reset'))]
seq = [l[1] + l[2][0] if l[0] == 'key' else 'reset' for l in lines]
ev = [e for e in seq if e != 'reset'][:28]
want = ['0x700e1d', '0x700e1u', '0x70038d', '0x700e1d', '0x70038u', '0x700e1u',   # '/': client Shift lifted
        '0x700e1d', '0x7001fd', '0x700e1u', '0x7001fu',                           # '@': AltGr dropped, Shift+2
        '0x700e2d', '0x70018d', '0x70018u', '0x700e2u', '0x70004d', '0x70004u',   # 'ä': Option+u, a
        '0x700e1d', '0x700e2d', '0x7001fd', '0x7001fu', '0x700e2u', '0x700e1u',   # '€': Option+Shift+2
        '0x700e1d', '0x700e1u', '0x7002ed', '0x700e1d', '0x7002eu', '0x700e1u']   # '=': client Shift lifted
ok = ev == want
print('German client keys -> US usages: %s (%d events)' % ('ok' if ok else 'MISMATCH %s' % ev, len(ev)))
bad += not ok
tail = seq[len(seq) - 2:]
held_ok = seq.count('reset') == 1 and tail == ['0x7001bd', 'reset']
print('client drops while holding x -> reset: %s (%s)' % ('ok' if held_ok else 'MISSING', ' '.join(seq[28:])))
bad += not held_ok
print('check-zrle: %s' % ('PASS' if not bad else 'FAIL'))
sys.exit(1 if bad else 0)
PY
