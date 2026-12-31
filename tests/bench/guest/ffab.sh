#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# ffab.sh: A/B of launch costs without and with the feature-flags shm (com.apple.featureflags.shm), which the
# init_featureflags boot task fails to create under xnu-um (P-PERF11). A = no shm (as booted), B = shm created by a
# late manual init_featureflags run (coreservicesd is up by then). Order A B A B, each with osascript/spawn/shtrue
# loops; "@@PERF ffab state X" precedes each phase's loop lines.
PB=/Library/xnu-um/perf/perfbench; F=com.apple.featureflags.shm
$PB loop osascript 10 > /dev/null 2>&1   # warm-up
phase() {
	echo "@@PERF ffab state $1 $($PB shm $F | grep -o 'open_ro [a-z]*')"
	$PB loop osascript 25; $PB loop spawn 12; $PB loop shtrue 12
}
phase A1
/usr/libexec/init_featureflags; echo "@@PERF ffab init_featureflags rc=$?"
phase B1
$PB shm $F unlink | grep '@@PERF shm'
phase A2
/usr/libexec/init_featureflags; echo "@@PERF ffab init_featureflags rc=$?"
phase B2
echo "@@PERF ffab end"
