# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part nosave: a build with SAVED=0. Each option for saved translations ends it with a message before anything runs.
r=0
no() { local want="a64run: .*-$1: this a64run is built without saved translations"
	timeout -s KILL 60 /e/a64run "-$@" > /o/$1.txt 2> /o/$1.err; local c=$?
	[ $c = 126 ] && [ ! -s /o/$1.txt ] && grep -q -- "$want" /o/$1.err && echo "-$1 refused ok" || { r=1; echo "-$1: rc $c WRONG"; tail -n 4 /o/$1.err; }; }
no A /o /d/d0
no L 100 /d/d0
no H /o /d/d0
no X /d/d0
no F
[ $r = 0 ] && echo "NOSAVETEST PASS" || echo "NOSAVETEST FAIL"
exit $r
