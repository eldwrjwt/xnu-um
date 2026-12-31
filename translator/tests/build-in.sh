# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Inside the containers of build.sh. linux: the build as it is. help: that build with our own user number as root and helper, and one folder for each test build; only what differs is compiled again.
set -e
B="-MMD -MP -DROOT=${U}u -DWORKER=${U}u"
trap 'echo "peak $(cat /sys/fs/cgroup/memory.peak)"' EXIT
mk() { make T=linux -j2 -f "${F:-/Makefile}" ND="$ND" "$@"; }
if [ "$1" = linux ]; then mk; exit; fi
# var NAME FROM "OBJECTS TO MAKE AGAIN" "DEFINITIONS"
var() {
	local n=$1 from=$2 x; mkdir -p "/o/$n"; cp -a "$from/o" "/o/$n/o"; cd "/o/$n"
	for x in $3; do [ -f "o/$x.o" ]; mv "o/$x.o" "$(basename "$x").o.other"; done
	mk DEP="$B $4"
}
cp -a /linux/o /o/o; cd /o; for x in save help; do mv o/our/$x.o $x.o.other; done; mk DEP="$B"
var sleep /o our/help "-DTEST_SLEEP -DMOST_TIME=2"
var small /o our/save "-DLEAST=8192"
var hold /o our/save "-DTEST_HOLD"
var tiny /o our/save "-DLEAST=256"
var door /o/tiny our/engine_dyn "-DLEAST=256 -DTEST_DOOR=40 -DTEST_DOORS=1"
var door2 /o/tiny our/engine_dyn "-DLEAST=256 -DTEST_DOOR=40 -DTEST_DOORS=2"
# for map-in.sh: the helper's own check of a new file has to find this
var spoil /o/tiny our/save "-DLEAST=256 -DTEST_SPOIL"
var few /o/tiny "our/help our/save" "-DLEAST=256 -DSTARTS=1000 -DMOST_HINTS=7"
var low /o/tiny our/help "-DLEAST=256 -DMOST_FILE=65536"
# for later-in.sh: hints 2 seconds after the start
var soon /o/tiny our/save "-DLEAST=256 -DSAVE_AFTER=2"
# for own-in.sh: each hold of the engine's lock by the clock and in the thread's own processor time, in copies of two engine files
mkdir /o/own; python3 -I /m/saved/owntime.py /dyn/src/dynarmic/backend/x64 /o/own
printf '%s\n' 'include /Makefile' 'o/dyn/backend/x64/a64_interface.o o/dyn/backend/x64/a64_loaded.o: o/dyn/backend/x64/%.o: /o/own/%.cpp' '	$(CXX) -std=c++20 $(OPT) $(DEF) $(ND) $(INC) $(DEP) -Wall -Wno-unused-function -include /m/saved/owntime.h -c $< -o $@' > /o/own/own.mk
F=/o/own/own.mk var own /o/tiny "dyn/backend/x64/a64_interface dyn/backend/x64/a64_loaded" "-DLEAST=256"
# for unmap-in.sh: 3 ms between the engine's lock and each unmapping of a mapped file's code
var unmap /o/tiny our/save "-DLEAST=256 -include /m/saved/slowunmap.h"
# the same with a fault that review found once: AttachSaved does not wait for the unmapping. The test must see it
mkdir /o/unmapopen; I=/dyn/src/dynarmic/backend/x64/a64_interface.cpp
sed '/^const char\* Jit::AttachSaved(/,/^}/{/^    std::unique_lock unmapping{shared.unmapping};$/d}' $I > /o/unmapopen/a64_interface.cpp
[ "$(diff $I /o/unmapopen/a64_interface.cpp | grep -c '^[<>]')" = 1 ] || { echo "error: AttachSaved does not look as this script expects"; exit 1; }
printf '%s\n' 'include /Makefile' 'o/dyn/backend/x64/a64_interface.o: /o/unmapopen/a64_interface.cpp' '	$(CXX) -std=c++20 $(OPT) $(DEF) $(ND) $(INC) $(DEP) -Wall -Wno-unused-function -c /o/unmapopen/a64_interface.cpp -o $@' > /o/unmapopen/open.mk
F=/o/unmapopen/open.mk var unmapopen /o/unmap dyn/backend/x64/a64_interface "-DLEAST=256"
[ "$(cat /o/unmapopen/a64run | sha256sum)" != "$(cat /o/unmap/a64run | sha256sum)" ]
