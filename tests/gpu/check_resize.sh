#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# check-resize: ExtendedDesktopSize / SetDesktopSize between vnc_client.py and test_vnc's emulated guest, which takes
# the preferred mode on a connect change (HOTPLUG) like WindowServer, except width 1000:
#   - a request becomes the guest's mode, the client gets status 0 and then a framebuffer of that size
#   - a burst settles: only the last of three requests is offered; sizes are clamped to 640x480 .. resizemax and
#     rounded (1001x601 -> 1000x600); a size the guest does not take, or takes and leaves within 2 s
#     (1104x700, like CoreDisplay without a display pipe), times out with status 2 and the guest's layout
#   - a size the host already has in a mode is offered as that mode, never added twice (boot199: 1600x900 twice)
#   - a request for the current size is answered at once; no screens is status 3; resize off (resize=0)
#     is status 1, with no offer and the framebuffer at the configured modes
#   - a client without ExtendedDesktopSize is counted and refused (it gets no answer)
# usage: check_resize.sh OUT   (OUT has test_vnc)
OUT=$1; T=$(dirname "$0"); C=$T/vnc_client.py
D=$(mktemp -d "$OUT/resize.XXXXXX")
"$OUT/test_vnc" "$OUT/out-vnc" 60 resize > "$D/serve.txt" 2> "$D/serve.err" &
sleep 1.5
S=$(sed -n 's/^serving \(.*\) for .*/\1/p' "$D/serve.txt")
[ -S "$S" ] || { echo "FAIL: no socket"; exit 1; }
python3 -I "$C" "$S" --quiet --extdesk setsize:1024,768 sizewait:5 setsize:800,600 setsize:960,600 setsize:1200,700 \
    sizewait:5 setsize:1001,601 sizewait:13 setsize:1104,700 sizewait:13 setsize:4000,3000 sizewait:5 setsize:100,100 sizewait:5 setsize:640,480 \
    sizewait:5 setsize:800,600 sizewait:5 setsize:640,480 sizewait:5 setsizeraw:00028001900000 sizewait:5 > "$D/ext.txt" || { echo "FAIL: ExtendedDesktopSize client"; exit 1; }
python3 -I "$C" "$S" --quiet setsize:800,600 wait:1 > "$D/classic.txt" || { echo "FAIL: classic client"; exit 1; }
wait
"$OUT/test_vnc" "$OUT/out-vnc" 5 noresize > "$D/serve0.txt" 2> "$D/serve0.err" &
sleep 1.5
S=$(sed -n 's/^serving \(.*\) for .*/\1/p' "$D/serve0.txt")
python3 -I "$C" "$S" --quiet --extdesk setsize:1024,768 sizewait:3 > "$D/off.txt" || { echo "FAIL: resize-off client"; exit 1; }
wait
python3 -I - "$D" <<'PY'
import sys
d = sys.argv[1]
rd = lambda f: open(d + '/' + f).read()
serve, err, ex, off, err0 = rd('serve.txt'), rd('serve.err'), rd('ext.txt'), rd('off.txt'), rd('serve0.err')
sw = [l for l in ex.splitlines() if l.startswith('sizewait:')]
want = ['status 0, layout 1024x768 (1 screen), framebuffer 1024x768', 'status 0, layout 1200x700 (1 screen), framebuffer 1200x700',
        'status 2, layout 1200x700 (1 screen), framebuffer 1200x700', 'status 2, layout 1200x700 (1 screen), framebuffer 1200x700',
        'status 0, layout 1280x800 (1 screen), framebuffer 1280x800',
        'status 0, layout 640x480 (1 screen), framebuffer 640x480', 'status 0, layout 640x480 (1 screen), framebuffer 640x480',
        'status 0, layout 800x600 (1 screen), framebuffer 800x600', 'status 0, layout 640x480 (1 screen), framebuffer 640x480',
        'status 3, layout 640x480 (1 screen), framebuffer 640x480']
checks = [
    ('resize on, framebuffer sized for resizemax', 'umdisplay: resize: the viewer may set the mode, up to 1280x800' in err and
     'modes: 2, max 1280x800' in serve and 'host_flags 0x1' in serve),
    ('answers, in order (status, layout, framebuffer)', len(sw) == len(want) and all(w in l for w, l in zip(want, sw))),
    ('guest modes: burst settled to its last, 1000x600 refused, 640x480 reused',
     [l for l in serve.splitlines() if l.startswith('guest:')] ==
     ['guest: mode 1024x768 (modes[2] of 3)', 'guest: mode 1200x700 (modes[3] of 4)', 'guest: keeps 1200x700, refuses 1000x600',
      'guest: mode 1104x700 (modes[2] of 4)', 'guest: back to 1200x700', 'guest: mode 1280x800 (modes[2] of 4)', 'guest: mode 640x480 (modes[3] of 4)',
      'guest: mode 800x600 (modes[1] of 4)', 'guest: mode 640x480 (modes[3] of 4)']),
    ('timeout logged', 'resize to 1000x600: the guest kept 1200x700 (not taken in 10 s)' in err),
    ('revert seen, then timeout', 'resize to 1104x700: the guest went back to 1200x700 after' in err and
     'resize to 1104x700: the guest kept 1200x700 (not taken in 10 s)' in err),
    ('per-client counts', 'resize 12 asked, 7 done' in err and '3 refused or timed out' in err),
    ('client without ExtendedDesktopSize refused', 'resize 1 asked, 0 done (0 ms average), 1 refused or timed out' in err),
    ('offers / taken', 'umdisplay: resize: 8 modes offered to the guest, 7 taken' in err),
    ('resize off (default): status 1, no offer, fb not grown', 'sizewait: status 1, layout 640x400' in off and
     'modes: 1, max 640x400' in rd('serve0.txt') and 'host_flags 0' in rd('serve0.txt') and 'may set the mode' not in err0 and
     'modes offered' not in err0),
]
bad = 0
for name, ok in checks:
    print('%s: %s' % (name, 'ok' if ok else 'FAIL'))
    bad += not ok
if bad:
    print('--- ext:\n' + ex + '--- serve:\n' + serve + '--- err:\n' + err[-3000:] + '--- off:\n' + off)
print('%s: check-resize' % ('FAIL' if bad else 'PASS'))
sys.exit(1 if bad else 0)
PY
