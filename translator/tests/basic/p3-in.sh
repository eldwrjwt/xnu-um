# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Read into dyn-in.sh: fork, exec and spawn. Everything is written below /o.
printf '#! /d/p3\tscript one  two \nnothing\n' > /o/s.sh && chmod 755 /o/s.sh
cp /d/p3 /o/plain && chmod 644 /o/plain
cp /d/p3 /o/w3 && chmod 755 /o/w3
run p3 0 -c /d/p3 all /d/p3 /usr/bin/true /usr/bin/env /o/s.sh /o/plain
run p3wx 0 /d/p3 wx
run p3inherit 0 /d/p3 inherit /o/w3
run p3plain 126 /o/plain args
for n in workloop workevents; do run p3$n 126 /d/p3 $n; done
run p3suspended 1 /d/p3 suspended	# no thread_resume and no workqueues in the stand-in: the rest needs XNU
run p3workqueue 3 /d/p3 workqueue
A=1 DYLD_FOO=bar run p3name 41 -d /d/fd -p /d/p3 "other name" args "" "two words"	# 41: all right but the signal, which is not ignored here
cp /d/p3 /o/q3 && chmod 755 /o/q3 && cp /o/s.sh /o/q.sh
cp /d/d0 /o/q0 && cp /d/fd /o/qfd
python3 -I -c 'import os; [os.setxattr("/o/" + f, "user.com.apple.quarantine", b"0083;0;test;") for f in ("q3", "q.sh", "q0", "qfd")]' || r=1
run p3q 126 /o/q3 say
run p3qs 0 /d/p3 marked /o/q.sh
run p3q0 126 -d /d/fd /o/q0
run p3qd 126 -d /o/qfd /d/d0
for n in p3q p3q0 p3qd; do why $n 'marked as downloaded'; done
why p3qs 'this script is marked as downloaded'
for n in 'port in its slot' 'has not run'; do grep -q "suspended: $n ok" /o/p3suspended.txt || r=1; done
grep -q 'before the setup refused ok' /o/p3workqueue.txt || r=1
why p3workloop 'workqueue events (call 375, flags 0) before it has set workqueues up'
why p3workevents 'workqueue events (call 374, flags 0x20) before it has set workqueues up'
why p3wx 'writable and executable at once'
why p3inherit 'has this file open for writing'
why p3plain 'does not allow to start it'
grep -q 'check: /d/p3: DYLD_ variables are for it' /o/p3.err || r=1
grep -q 'P3 PASS' /o/p3.txt || r=1
grep -A3 'native environment:' /o/p3.txt | grep -q '^DYLD_FOO=bar' || r=1
! grep -q 'DYLD_SHARED_REGION\|A64RUN_' /o/p3.txt || { echo "p3: the native program saw a64run's variables"; r=1; }
clang-19 -O1 -Wall -Wextra -o /o/proctest /t/proctest.c && /o/proctest || r=1
grep -hE ' BAD|PASS|FAIL' /o/p3.txt; tail -qn 1 /o/p3wx.err /o/p3inherit.err /o/p3plain.err; tail -n 3 /o/p3.err
