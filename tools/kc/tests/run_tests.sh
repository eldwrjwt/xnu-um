#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run inside xnu-um-dev: sh tools/kc/tests/run_tests.sh
set -e
export PYTHONDONTWRITEBYTECODE=1
D=$(dirname "$0"); KC=$D/..
T=${TMPDIR:-/tmp}/xnu-um-research-kctest; mkdir -p $T
python3 $KC/test_scan_arm64.py
clang-19 -target x86_64-apple-macos26.0 -c $D/x86_priv.S -o $T/x86_priv.o
ld64.lld-19 -arch x86_64 -platform_version macos 26.0 26.0 -dylib -o $T/x86_priv.dylib $T/x86_priv.o
python3 $KC/kcinventory.py $T/x86_priv.dylib --json $T/x86.json --md $T/x86.md 2>/dev/null
python3 $KC/test_scan_x86_64.py $T/x86.json
# fat input: wrap the x86_64 dylib in a universal file and check the slice is picked
/opt/unixnu-linux/CommandLineTools/usr/bin/lipo -create $T/x86_priv.dylib -output $T/x86_priv_fat.dylib
python3 $KC/kcinventory.py $T/x86_priv_fat.dylib --arch x86_64 --json $T/x86fat.json 2>/dev/null
python3 $KC/test_scan_x86_64.py $T/x86fat.json
