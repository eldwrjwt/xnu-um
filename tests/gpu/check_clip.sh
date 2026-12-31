#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# check-clip: the clipboard (dev_display.h 1.2) between vnc_client.py and test_vnc's emulated guest agent, both ways:
#   - a classic client gets the guest's UTF-8 text as Latin-1 ('?' past U+00FF), and its Latin-1 text reaches the
#     guest as UTF-8 with CRLF -> LF; a 1 MiB + 1 text is dropped and the stream stays in sync (the next text arrives)
#   - an Extended Clipboard client gets the exact UTF-8 (notify -> request -> provide), its notify/provide reach the
#     guest exactly, invalid UTF-8 bytes become '?', and corrupt or short messages are dropped (the stream stays in sync)
# usage: check_clip.sh OUT   (OUT has test_vnc)
OUT=$1; T=$(dirname "$0"); C=$T/vnc_client.py
D=$(mktemp -d "$OUT/clip.XXXXXX")
"$OUT/test_vnc" "$OUT/out-vnc" 16 clip > "$D/serve.txt" 2> "$D/serve.err" &
sleep 1.5
S=$(sed -n 's/^serving \(.*\) for .*/\1/p' "$D/serve.txt")
[ -S "$S" ] || { echo "FAIL: no socket"; exit 1; }
python3 -I "$C" "$S" --quiet clipwait:4 'cut:caf\u00e9\r\nx' cutn:1048577 xraw:1000000100 cut:ok wait:0.5 > "$D/classic.txt" || { echo "FAIL: classic client"; exit 1; }
sleep 0.5   # the guest polls every 100 ms: let it see the disconnect (enabled 1 -> 0 -> 1 writes its text again)
python3 -I "$C" "$S" --quiet --xclip clipwait:4 'cutx:\u65e5\u672c\u8a9e \u2713' cutxhex:41ff42 xraw:10000001deadbeef xraw:00 'cutxp:p\r\nq' wait:0.5 > "$D/ext.txt" || { echo "FAIL: extended client"; exit 1; }
wait
python3 -I - "$D" <<'PY'
import sys
d = sys.argv[1]
serve = open(d + '/serve.txt').read().splitlines()
err = open(d + '/serve.err').read()
cl = open(d + '/classic.txt').read()
ex = open(d + '/ext.txt').read()
got = [l for l in serve if l.startswith('clip-in ')]
want = ['clip-in 7: caf\\xc3\\xa9\\x0ax', 'clip-in 2: ok',
        'clip-in 13: \\xe6\\x97\\xa5\\xe6\\x9c\\xac\\xe8\\xaa\\x9e \\xe2\\x9c\\x93', 'clip-in 3: A?B', 'clip-in 3: p\\x0aq']
checks = [
    ('clipboard on in the guest header', any(l.startswith('clipboard: on') for l in serve)),
    ('guest -> classic client (Latin-1)', "clip from server (latin1) 18 chars: 'Gr\\xfc\\xdfe ? 5\\nline2 ??'" in cl),
    ('guest -> Extended Clipboard client (UTF-8)',
     "clip from server (extended) 18 chars: 'Gr\\xfc\\xdfe \\u20ac 5\\nline2 \\u65e5\\u672c'" in ex),
    ('client -> guest texts, in order', got == want),
    ('1 MiB + 1 text and an unoffered Extended message dropped, counted', 'clipboard 2 in (9 B), 1 out (26 B), 2 dropped' in err),
    ('extended: corrupt zlib and a 1-byte message dropped, counted', 'clipboard 3 in (19 B), 1 out (26 B), 2 dropped (Extended Clipboard)' in err),
]
bad = 0
for name, ok in checks:
    print('%s: %s' % (name, 'ok' if ok else 'FAIL'))
    bad += not ok
if bad:
    print('guest got: %r' % got)
    print(cl, ex, err, sep='\n---\n')
print('%s: check-clip' % ('FAIL' if bad else 'PASS'))
sys.exit(1 if bad else 0)
PY
