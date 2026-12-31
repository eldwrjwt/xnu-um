#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/kprof.sh [SECS [SETTLE_S [MAXLOAD]]]: XNU kernel-time profile of a GUI animation scene (perf agent,
# coordinator 2026-12-24: WindowServer spends about 68 us of guest-kernel time per call in GPU's boot 250). Run with
# bench.sh PERFREC=1: "@@PERF loopstart anim SECS" makes tools/bench/perfrec.py run `perf record --all-user -g` on the
# xnu-um process (the XNU kernel is user code on the host) for SECS-3 s; tools/bench/perfsym.py symbolizes it.
# Scene = GPU's S6: the 60x60 box animation (their anim.js, written here), no viewer. Steps: wait for the Dock, settle
# SETTLE_S [90] s, quit leftover apps, start the animation as uid 501, 15 s in: WindowServer counters, the perf window
# (SECS [30] s), counters again, then sc_usage of WindowServer for 12 s (call names and counts, after the window).
SECS=${1:-30}; SETTLE=${2:-90}; MAXLOAD=${3:-0}
B=$(sysctl -n kern.boottime | sed 's/^{ sec = \([0-9]*\),.*/\1/')
T() { echo $(( $(date +%s) - B )); }
U() { launchctl asuser 501 sudo -u user env LANG=en_US.UTF-8 "$@"; }
n=0
while ! ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
	n=$((n + 1)); [ $n -gt 300 ] && { echo "@@PERF kp no Dock after 600 s"; break; }
	sleep 2
done
echo "@@PERF kp dock at uptime $(T)"
sleep "$SETTLE"
# MAXLOAD > 0: then wait (at most 900 s) until the 1-minute load is below MAXLOAD (the post-login storm is over)
w=0
while [ "$MAXLOAD" != 0 ] && [ $w -lt 900 ] && ! sysctl -n vm.loadavg | awk -v m="$MAXLOAD" '{ exit !($2 < m) }'; do sleep 10; w=$((w + 10)); done
echo "@@PERF kp settled at uptime $(T) after ${w}s more, load $(sysctl -n vm.loadavg)"
for a in Safari Preview TextEdit Terminal; do pkill -TERM -x "$a" 2>/dev/null; done
sleep 3
cat > /private/tmp/xnu-um-kp-anim.js <<'EOF'
ObjC.import('Cocoa');
var app = $.NSApplication.sharedApplication;
app.setActivationPolicy($.NSApplicationActivationPolicyRegular);
var win = $.NSWindow.alloc.initWithContentRectStyleMaskBackingDefer($.NSMakeRect(80, 120, 400, 300), 15, 2, false);
win.title = 'xnu-um anim';
var box = $.NSBox.alloc.initWithFrame($.NSMakeRect(0, 120, 60, 60));
box.boxType = 4;
box.borderWidth = 0;
box.fillColor = $.NSColor.redColor;
win.contentView.addSubview(box);
win.makeKeyAndOrderFront(null);
app.activateIgnoringOtherApps(true);
var ticks = 0, x = 0;
var info = $.NSProcessInfo.processInfo;
function note() {
	var s = $.NSString.stringWithString(ticks + ' ' + Math.round(info.systemUptime * 1000) + '\n');
	s.writeToFileAtomicallyEncodingError('/private/tmp/xnu-um-kp-anim.txt', true, $.NSUTF8StringEncoding, null);
}
note();
$.NSTimer.scheduledTimerWithTimeIntervalRepeatsBlock(1.0 / 60, true, function (t) {
	x = (x + 4) % 340;
	box.setFrameOrigin($.NSMakePoint(x, 120));
	ticks++;
	if (ticks % 60 === 0)
		note();
});
app.run;
EOF
chmod 0644 /private/tmp/xnu-um-kp-anim.js
U osascript -l JavaScript /private/tmp/xnu-um-kp-anim.js >/private/tmp/xnu-um-kp-anim.log 2>&1 &
sleep 15
WS=$(pgrep -x WindowServer | head -1)
ws() {
	echo "@@PERF kp $1 uptime $(T) anim $(cat /private/tmp/xnu-um-kp-anim.txt 2>/dev/null) load $(sysctl -n vm.loadavg)"
	echo "@@PERF kp $1 ws_time $(ps -o utime=,time= -p "$WS")"
	top -l 1 -pid "$WS" -stats pid,faults,cow,msgsent,msgrecv,sysbsd,sysmach,csw,time 2>&1 | tail -1 | sed "s/^/@@PERF kp $1 ws_top /"
	ps -axro pcpu=,time=,ucomm= | head -8 | tr -s ' ' | sed "s/^/@@PERF kp $1 top /"
}
ws begin
echo "@@PERF loopstart anim $SECS"
sleep "$SECS"
ws end
TERM=vt100 sc_usage -l -e -s 4 WindowServer </dev/null >/private/tmp/xnu-um-kp-scu.txt 2>&1 &
sp=$!
echo "@@PERF kp sc_usage start uptime $(T)"
sleep 12
kill -INT $sp 2>/dev/null; sleep 1; kill -KILL $sp 2>/dev/null
echo "@@PERF kp sc_usage end uptime $(T) lines $(wc -l < /private/tmp/xnu-um-kp-scu.txt)"
tail -120 /private/tmp/xnu-um-kp-scu.txt | sed 's/^/@@PERF kp scu /'
ws after
pkill -x osascript
echo "@@PERF kp done uptime $(T)"
