#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# ffrepro.sh: reproduce the boot-time init_featureflags SIGABRT and ctkd's CarbonCore abort in a text boot.
# Both happen when CarbonCore cannot reach coreservicesd and builds its FileIDTree volume table in-process
# (init_featureflags runs as a launchd boot task before coreservicesd exists; ctkd's sandbox denies the lookup).
# Here the lookup is denied with sandbox-exec, so the same in-process path runs from the CMD shell.
# Lines are prefixed "@@PERF ffrepro".
P='(version 1)(allow default)(deny mach-lookup (global-name "com.apple.CoreServices.coreservicesd"))'
J='ObjC.import("Foundation"); var u=$.NSURL.fileURLWithPath("/"); var r=u.resourceValuesForKeysError($(["NSURLVolumeNameKey"]), Ref()); JSON.stringify(ObjC.deepUnwrap(r))'
sec() { echo "@@PERF ffrepro $1"; }
sec shm-at-shell; /Library/xnu-um/perf/perfbench shm 2>&1 | grep 'open_ro'
sec ff-no-coreservicesd
/usr/bin/sandbox-exec -p "$P" /usr/libexec/init_featureflags 2>&1; echo "rc=$?"
/Library/xnu-um/perf/perfbench shm 2>&1 | grep 'open_ro'
sec volurl-no-coreservicesd
/usr/bin/sandbox-exec -p "$P" /usr/bin/osascript -l JavaScript -e "$J" 2>&1; echo "rc=$?"
sec volurl-with-coreservicesd
/usr/bin/osascript -l JavaScript -e "$J" 2>&1; echo "rc=$?"
sec ff-with-coreservicesd
/usr/libexec/init_featureflags 2>&1; echo "rc=$?"
/Library/xnu-um/perf/perfbench shm 2>&1 | grep 'open_ro'
sleep 20
sec log
log show --last 2m --style compact --predicate 'eventMessage CONTAINS "FileIDTree" OR eventMessage CONTAINS "Failed bootstrap_lookup2"' 2>&1 | grep -v '^Timestamp' | head -20
sec reports
ls -t /Library/Logs/DiagnosticReports 2>&1 | head -6
for f in $(ls -t /Library/Logs/DiagnosticReports/*.ips 2>/dev/null | head -4); do
	echo "$f: $(grep -o '"asi" : {[^}]*}' "$f" | tr -d '\n' | head -c 400)"
done
sec end
