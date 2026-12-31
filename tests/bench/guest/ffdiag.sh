#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# ffdiag.sh: why init_featureflags (launchd boot task) and ctkd abort under xnu-um. Prints, from this boot only:
# the mount table, the launchd/os_log lines of init_featureflags, a manual re-run of init_featureflags (stderr +
# exit status), the FeatureFlags dirs, a volume-property lookup through Foundation (the CarbonCore FSNode path
# ctkd aborts in), and CarbonCore/ctkd log lines. Output lines are prefixed per section with "@@PERF ffdiag".
bt=$(sysctl -n kern.boottime | sed 's/^{ sec = \([0-9]*\),.*/\1/')
st=$(date -r "$bt" '+%Y-%m-%d %H:%M:%S')
sec() { echo "@@PERF ffdiag $1"; }
sec mount; mount 2>&1
sec statfs-root; /bin/df -P / /System/Volumes/Data 2>&1
sec mount-devs   # st_dev, root inode, fs type per mount point: CarbonCore keys its volume table by device id
mount | sed -n 's/^.* on \(.*\) (\([^,]*\).*/\1|\2/p' | while IFS='|' read -r m t; do
	echo "$(stat -f '%d %i' "$m" 2>&1) $t $m"
done
sec log-featureflags
log show --start "$st" --info --debug --style compact \
	--predicate 'process == "init_featureflags" OR subsystem BEGINSWITH "com.apple.featureflags" OR eventMessage CONTAINS[c] "init_featureflags"' 2>&1 | head -60
sec dirs
ls -lad /Library/Preferences/FeatureFlags /Library/Preferences/FeatureFlags/* /System/Library/FeatureFlags 2>&1 | head -20
sec shm-before   # did the boot-task instance create its shm? does POSIX shm work here?
/Library/xnu-um/perf/perfbench shm 2>&1 | grep '@@PERF shm'
sec rerun
/usr/libexec/init_featureflags 2>&1; echo "init_featureflags rc=$?"
sec shm-after
/Library/xnu-um/perf/perfbench shm 2>&1 | grep '@@PERF shm'
sec rerun2
/usr/libexec/init_featureflags 2>&1; echo "init_featureflags rc=$?"
sec log-rerun
log show --last 30s --info --debug --style compact --predicate 'process == "init_featureflags"' 2>&1 | tail -30
sec volurl
/usr/bin/osascript -l JavaScript -e 'ObjC.import("Foundation"); var u=$.NSURL.fileURLWithPath("/"); var e=Ref(); var r=u.resourceValuesForKeysError($(["NSURLVolumeNameKey","NSURLVolumeUUIDStringKey","NSURLVolumeIsRootFileSystemKey"]), e); JSON.stringify(ObjC.deepUnwrap(r))' 2>&1
echo "volurl rc=$?"
sec log-ctkd     # errors and faults of ctkd (the CarbonCore FSNode_VolumeMounted abort message), first 80
log show --start "$st" --info --debug --style compact \
	--predicate 'process == "ctkd" AND (messageType == error OR messageType == fault OR subsystem == "com.apple.CarbonCore")' 2>&1 | grep -v '^Timestamp' | grep -v FLIPPERS | head -80
sec log-reportcrash   # when ReportCrash starts and finishes each report
log show --start "$st" --info --style compact --predicate 'process == "ReportCrash"' 2>&1 | grep -v '^Timestamp' | head -40
sec crashes
ls -la /Library/Logs/DiagnosticReports /var/db/DiagnosticReports 2>&1 | tail -20
sec end
