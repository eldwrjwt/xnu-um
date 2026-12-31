#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/iconlong.sh [MINUTES [SETTLE_S]]: does iconservicesagent settle? (logged-in desktop, GUI=1 AUTOLOGIN=1)
#   right after the Dock: the store state, the boot's iconservices / CacheDelete log lines that look like a purge
#   (icl-bootlog.txt) and a stat probe of app bundles, icon resources and the store files (inode, mtime, ctime,
#   birth time, generation: compare across boots and minutes for hostfs timestamp or inode drift);
#   after SETTLE_S [30] s, once a minute for MINUTES [20]: CPU and faults of iconservicesagent / iconservicesd / Dock /
#   WindowServer (faultsamp tasks), the system store's file count / KiB / newest file, the user store's count, free
#   space of / and /System/Volumes/Data as the guest sees it, the minute's iconservices log counts (new store entries,
#   index adds and removes, RenderBox precondition failures, refused Metal pipelines, "layer data size zero",
#   generation requests), the stat probe again; when the system store loses half its files in a minute, all log
#   lines of the last 2 minutes that mention iconservices, CacheDelete or purging (icl-wipe-mN.txt);
#   at the start the full vmmap of iconservicesagent and iconservicesd and their open store files (lsof).
# "@@PERF icl ..." lines; files in /private/var/tmp/xnu-um-perf.
MIN=${1:-20}; SETTLE=${2:-30}
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf; mkdir -p $T
/usr/bin/caffeinate -dimsu > /dev/null 2>&1 &
CAF=$!
ST=/Library/Caches/com.apple.iconservices.store
PURGE='purg|wip|clear|reset|invalidat|delet|remov|evict|limit|quota|size|version|mismatch|corrupt|rebuild|cache_delete|CacheDelete'
probe() {
	for f in /System/Applications/Calculator.app /System/Applications/Calculator.app/Contents/Resources/AppIcon.icns \
	    /System/Applications/Calculator.app/Contents/Resources/Assets.car /System/Applications/TextEdit.app \
	    /System/Library/CoreServices/Finder.app /Applications/Safari.app \
	    /System/Library/CoreServices/CoreTypes.bundle/Contents/Resources/Assets.car \
	    "$ST" "$ST/store.index" "$ST/__cache_info__" /private/var/folders/*/*/C/com.apple.iconservices \
	    /private/var/folders/*/*/C/com.apple.iconservices/store.index; do
		[ -e "$f" ] || continue
		/usr/bin/stat -f "@@PERF icl stat m=$1 ino=%i dev=%d mtime=%m ctime=%c birth=%B gen=%v size=%z %N" "$f" 2> /dev/null
	done
}
echo "@@PERF icl early files=$(/bin/ls -1 $ST 2> /dev/null | wc -l | tr -d ' ') kib=$(/usr/bin/du -sk $ST 2> /dev/null | cut -f1)"
/bin/ls -la $ST > $T/icl-store-early.txt 2>&1
probe 0
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
	n=$((n + 1)); [ $n -gt 300 ] && { echo "@@PERF icl error no Dock after 600 s"; break; }
	sleep 2
done
echo "@@PERF icl dock files=$(/bin/ls -1 $ST 2> /dev/null | wc -l | tr -d ' ') kib=$(/usr/bin/du -sk $ST 2> /dev/null | cut -f1)"
BT=$(/usr/sbin/sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\).*/\1/')
BS=$(/bin/date -r "$BT" '+%Y-%m-%d %H:%M:%S')
/usr/bin/log show --style compact --info --debug --start "$BS" --predicate \
    'process == "iconservicesd" OR process == "iconservicesagent" OR process == "deleted" OR subsystem == "com.apple.cache_delete"' \
    > $T/icl-bootlog-all.txt 2>&1
grep -a -i -E "$PURGE" $T/icl-bootlog-all.txt > $T/icl-bootlog.txt
echo "@@PERF icl bootlog lines=$(wc -l < $T/icl-bootlog-all.txt | tr -d ' ') purge_like=$(wc -l < $T/icl-bootlog.txt | tr -d ' ')"
grep -a -v 'ADDING_NEW_STORE_ENTRY\|ADDED_INDEX_ITEM\|REMOVE_INDEX_ITEM' $T/icl-bootlog.txt | head -40 | cut -c1-260 | sed 's/^/@@PERF icl bootlog /'
sleep "$SETTLE"
A=$(/usr/bin/pgrep -x iconservicesagent | head -1)
D=$(/usr/bin/pgrep -x iconservicesd | head -1)
echo "@@PERF icl agent=$A daemon=$D"
/usr/bin/vmmap $A > $T/vmmap-agent.txt 2>&1
[ -n "$D" ] && /usr/bin/vmmap $D > $T/vmmap-daemon.txt 2>&1
grep -a -E 'iconservices|\.car|store' $T/vmmap-agent.txt | head -30 | sed 's/^/@@PERF icl vmmap agent /' | cut -c1-230
[ -n "$D" ] && grep -a -E 'iconservices|\.car|store' $T/vmmap-daemon.txt | head -30 | sed 's/^/@@PERF icl vmmap daemon /' | cut -c1-230
/usr/sbin/lsof -p "$A${D:+,$D}" 2> /dev/null | grep -a -E 'iconservices|\.car' | sed 's/^/@@PERF icl lsof /' | cut -c1-230
i=0
prev=$(/bin/ls -1 $ST 2> /dev/null | wc -l | tr -d ' ')
while [ $i -lt "$MIN" ]; do
	t0=$(date '+%Y-%m-%d %H:%M:%S')
	sleep 60
	i=$((i + 1))
	$P/faultsamp tasks | grep -E ' (iconservicesagent|iconservicesd|Dock|WindowServer) ' | sed "s/^@@PERF fs task/@@PERF icl task m=$i/"
	nf=$(/bin/ls -1 $ST 2> /dev/null | wc -l | tr -d ' ')
	uf=$(/bin/ls -1 /private/var/folders/*/*/C/com.apple.iconservices 2> /dev/null | wc -l | tr -d ' ')
	echo "@@PERF icl store m=$i files=$nf kib=$(/usr/bin/du -sk $ST | cut -f1) newest=$(/bin/ls -1t $ST | head -1) user_files=$uf"
	/bin/df -k / /System/Volumes/Data 2> /dev/null | tail -n +2 | sed "s/^/@@PERF icl df m=$i /"
	/usr/bin/log show --style compact --info --start "$t0" --predicate 'process == "iconservicesagent" OR process == "iconservicesd"' > $T/icl-log.txt 2>&1
	c() { grep -c "$1" $T/icl-log.txt; }
	echo "@@PERF icl log m=$i lines=$(wc -l < $T/icl-log.txt | tr -d ' ') add=$(c ADDING_NEW_STORE_ENTRY) idx=$(c ADDED_INDEX_ITEM) rm=$(c REMOVE_INDEX_ITEM) rbfail=$(c 'renderbox:error') refused=$(c 'pipeline refused') zero=$(c 'layer data size zero') noimg=$(c 'Failed to find named image') serfail=$(c 'Failed to serialize')"
	[ $i -eq 1 ] && /bin/cp $T/icl-log.txt $T/icl-log-m1.txt
	probe $i
	if [ "$prev" -gt 20 ] && [ "$nf" -lt $((prev / 2)) ]; then
		/usr/bin/log show --style compact --info --debug --last 2m > $T/icl-wipe-all-m$i.txt 2>&1
		grep -a -i -E 'iconservices|cache_delete|CacheDelete|deleted\[|purg' $T/icl-wipe-all-m$i.txt > $T/icl-wipe-m$i.txt
		echo "@@PERF icl wipe m=$i files $prev -> $nf; log lines $(wc -l < $T/icl-wipe-all-m$i.txt | tr -d ' '), matching $(wc -l < $T/icl-wipe-m$i.txt | tr -d ' ')"
		grep -a -i -E "$PURGE" $T/icl-wipe-m$i.txt | grep -a -v 'ADDING_NEW_STORE_ENTRY\|ADDED_INDEX_ITEM' | head -40 | cut -c1-260 | sed "s/^/@@PERF icl wipelog m=$i /"
		/bin/ls -la $ST > $T/icl-store-wipe-m$i.txt 2>&1
	fi
	prev=$nf
done
/bin/cp $T/icl-log.txt $T/icl-log-last.txt
kill $CAF 2> /dev/null
