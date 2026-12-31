# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part push: the four places of the static form where a call can be pushed out before the kernel saw it (unit/pushed.py takes these functions out of st.c and shost.c).
# Not the static form itself: only these functions, in a small Linux program.
python3 -I /t/pushed.py /thr/st.c /as/shost.c /o/push.c && clang-19 -O0 -Wall -Wno-unused-function -o /o/push /o/push.c || { echo "PUSHTEST: does not build"; exit 1; }
want() { printf 'st_sys value 77 made 1\nst_sys-error value 9 made 1\nst_trap value 77 made 1\nresume value 5 made %s\nas_vm_map value 0 made 1\naddress 0x5000\nrpc value 5 made %s\n' "$1" "$1"; }
r=0
# not pushed, once, three times; then with an interrupted message as well
for c in "0 0 1" "1 0 1" "3 0 1" "0 1 2" "2 1 2"; do
	set -- $c
	timeout -s KILL 20 /o/push "$1" "$2" > "/o/$1-$2.txt"; e=$?
	[ $e = 0 ] && [ "$(cat "/o/$1-$2.txt")" = "$(want "$3")" ] && echo "pushed $1 interrupted $2: ok" || { r=1; echo "pushed $1 interrupted $2: WRONG, rc $e"; cat "/o/$1-$2.txt"; }
done
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "PUSHTEST PASS" || echo "PUSHTEST FAIL"
exit $r
