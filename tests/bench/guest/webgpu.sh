#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/webgpu.sh [ARMS [SECS [SETTLE_S]]]: Safari's WebKit GPU process during its first SECS [6] s
# (logged-in desktop, GUI=1 AUTOLOGIN=1). Safari kills that process as "unresponsive" 3 s after its connection opens
# when the GPU process's main thread cannot answer (metal agent, boots 82-83).
#   1. wait for the Dock (uid 501), then SETTLE_S [30] s; window restore off for the user (each launch starts alike);
#   2. one Safari launch per word of ARMS [cold,warm,recompile], each a fresh `open -a Safari PAGE` after the last
#      Safari was quit:
#        cold       whatever state the run root is in (first launch on a fresh upper: no compiled sandbox)
#        warm       right after the previous launch (compiled sandbox present, pages warm)
#        recompile  the GPU process's CompiledSandbox moved aside first (mv, kept as .aside-EPOCH): the profile
#                   compile again, with warm pages
#        sample     like warm, with `sample com.apple.WebKit.GPU 5 1 -wait -mayDie` taking stacks of the first process
#      During each, `faultsamp watch com.apple.WebKit.GPU SECS 100 3`: per-sample faults, Mach messages, syscalls,
#      CPU and thread states of the GPU process (up to 3 instances: respawns), then the top processes by CPU in the
#      window. faultsamp prints "@@PERF loopstart gpu_ARM_wN SECS+3" when instance N appears, so
#      tools/bench/perfrec.py records the host side of that window (CPU per thread kind, and with PERFREC_PERF=1
#      perf samples of the XNU kernel and host runtime).
#   3. per launch, the WebKit milestones from `log show` (GPUProcess::GPUProcess, initializeGPUProcess,
#      createGPUConnectionToWebProcess, Safari's didFinishLaunching / connectionWillOpen / didBecomeUnresponsive), the
#      sandbox-denied look-ups (xpc_error=[159]), and the CompiledSandbox file before / after.
# Result lines: "@@PERF b web_<arm>_kills N count", "@@PERF b web_<arm>_gpu_init_ms MS ms" (GPUProcess::GPUProcess to
# createGPUConnectionToWebProcess of the first instance).
ARMS=${1:-cold,warm,recompile}; SECS=${2:-6}; SETTLE=${3:-30}
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf; mkdir -p $T
/usr/bin/caffeinate -dimsu > /dev/null 2>&1 &
CAF=$!
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
	n=$((n + 1)); [ $n -gt 300 ] && { echo "@@PERF web error no Dock after 600 s"; break; }
	sleep 2
done
echo "@@PERF web dock procs=$(/bin/ps -axo pid= | wc -l | tr -d ' ')"
sleep "$SETTLE"
PAGE=$T/webtest.html
cat > $PAGE <<'EOF'
<!doctype html><html><head><title>xnu-um webgpu</title><style>
#a{width:120px;height:120px;background:red;transform:rotate(20deg)}
#b{width:120px;height:120px;background:green;transform:scale3d(1,1,1)}
</style></head><body><div id=a></div><div id=b></div><canvas id=c width=120 height=120></canvas>
<script>var g=document.getElementById('c').getContext('2d');g.fillStyle='blue';g.fillRect(0,0,120,120);</script>
</body></html>
EOF
chmod 644 $PAGE
/bin/launchctl asuser 501 /usr/bin/sudo -u user /usr/bin/defaults write -g NSQuitAlwaysKeepsWindows -bool false
/bin/launchctl asuser 501 /usr/bin/sudo -u user /usr/bin/defaults write com.apple.Safari AlwaysRestoreSessionAtLaunch -bool false
csb() { /usr/bin/find /private/var/folders -path '*/C/com.apple.WebKit.GPU.Sandbox/CompiledSandbox' 2>/dev/null | head -1; }
for arm in $(echo "$ARMS" | tr ',' ' '); do
	f=$(csb)
	if [ "$arm" = recompile ] && [ -n "$f" ]; then
		/bin/mv "$f" "$f.aside-$(date +%s)" && f=
	fi
	echo "@@PERF web $arm compiled_sandbox_before=${f:-none} $( [ -n "$f" ] && stat -f 'size=%z mtime=%m' "$f")"
	echo "@@PERF web $arm vm pressure_level=$(/usr/sbin/sysctl -n kern.memorystatus_vm_pressure_level) $(/usr/bin/vm_stat | awk -F: '/Pages free|Pages occupied by compressor|Pageouts|Swapouts/ { k = $1; gsub(/ /, "_", k); v = $2; gsub(/[ .]/, "", v); printf "%s=%s ", k, v }')"
	st=$(date '+%Y-%m-%d %H:%M:%S')
	# stderr to the console first (the loopstart marker for perfrec, when the process appears), stdout to the file
	$P/faultsamp watch com.apple.WebKit.GPU "$SECS" 100 3 240 gpu_$arm 2>&1 > $T/wg-$arm.txt &
	W=$!
	SP=
	if [ "$arm" = sample ]; then
		/usr/bin/sample com.apple.WebKit.GPU 5 1 -wait -mayDie -file $T/gpu-sample.txt > $T/sample-out.txt 2>&1 &
		SP=$!
	fi
	sleep 1
	o0=$(date +%s)
	/bin/launchctl asuser 501 /usr/bin/sudo -u user /usr/bin/open -a Safari "file://$PAGE"
	echo "@@PERF web $arm open rc=$? open_s=$(( $(date +%s) - o0 )) open_epoch=$o0"
	wait $W
	cat $T/wg-$arm.txt
	[ -n "$SP" ] && { wait $SP; echo "@@PERF web sample $(head -c 300 $T/sample-out.txt | tr '\n' ' ')"; }
	sleep 45
	/usr/bin/log show --style compact --start "$st" --end "$(date '+%Y-%m-%d %H:%M:%S')" \
	    --predicate 'process BEGINSWITH "com.apple.WebKit" OR process == "Safari"' > $T/log-web-$arm.txt 2>&1
	echo "@@PERF web $arm log lines=$(wc -l < $T/log-web-$arm.txt | tr -d ' ')"
	grep -E 'GPUProcess::(GPUProcess|initializeGPUProcess|createGPUConnectionToWebProcess)|GPUProcessProxy::(didFinishLaunching|connectionWillOpen|didBecomeUnresponsive|gpuProcessExited)|_dirhelper_update_tmpdir' \
	    $T/log-web-$arm.txt | grep -E 'WebKit.GPU|Safari' | sed -E 's/^[0-9-]+ ([0-9:.]+) [A-Za-z]+ +([^ ]+) .*(GPUProcess[A-Za-z]*::[A-Za-z]+|_dirhelper_update_tmpdir).*/@@PERF web ms '"$arm"' \1 \2 \3/'
	echo "@@PERF web $arm denied_lookups=$(grep -c 'WebKit.GPU.*xpc_error=\[159' $T/log-web-$arm.txt)"
	k=$(grep -c 'GPUProcessProxy::didBecomeUnresponsive' $T/log-web-$arm.txt)
	echo "@@PERF b web_${arm}_kills $k count n=1 min=$k max=$k note=GPU_process_killed_unresponsive_in_45s"
	awk -v arm="$arm" '
	    function pidof(x, q, r) { split(x, q, "["); split(q[2], r, ":"); return r[1] }
	    / com\.apple\.WebKit\.GPU\[/ && /GPUProcess::GPUProcess:/ && a == "" { a = $2; ap = pidof($4) }
	    / com\.apple\.WebKit\.GPU\[/ && /createGPUConnectionToWebProcess/ && a != "" && b == "" && pidof($4) == ap { b = $2 }
	    function s(x, p) { split(x, p, ":"); return p[1] * 3600 + p[2] * 60 + p[3] }
	    END { if (a != "" && b != "") { v = (s(b) - s(a)) * 1000; printf "@@PERF b web_%s_gpu_init_ms %.0f ms n=1 min=%.0f max=%.0f note=GPUProcess_ctor_to_createGPUConnection_first_instance\n", arm, v, v, v }
	          else if (a != "") printf "@@PERF web %s gpu_init first instance %s never reached createGPUConnectionToWebProcess\n", arm, ap }' \
	    $T/log-web-$arm.txt
	f=$(csb)
	echo "@@PERF web $arm compiled_sandbox_after=${f:-none} $( [ -n "$f" ] && stat -f 'size=%z mtime=%m' "$f")"
	/bin/ps -axo pid=,time=,rss=,comm= | grep -E 'Safari|WebKit' | grep -v grep | sed "s/^/@@PERF web $arm ps /"
	$P/appwin quit Safari
	sleep 10
done
kill $CAF 2>/dev/null
echo "@@PERF web done"
