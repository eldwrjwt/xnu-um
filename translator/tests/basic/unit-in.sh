# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part unit: three pieces by themselves: the priority flags of a workqueue thread (src/wqflags.h), the app sandbox's rule (static/as/entry.c), and signing examples of the engine's cipher, which an own kernel has to make alike.
r=0
clang-19 -Wall -Wextra -O1 -o /o/wqflags /t/wqflags.c && /o/wqflags || r=1
clang-19 -std=gnu17 -Wall -Wextra -O1 -DA64_STATIC -I/src -I/as -o /o/entrytest /t/entrytest.c /as/entry.c && /o/entrytest || r=1
clang++-19 -std=c++20 -O1 -I/dyn/src -isystem /dyn/externals/mcl/include -o /o/pacvec /t/pacvec.cc /e/o/dyn/common/crypto/qarma.o && /o/pacvec > /o/pacvec.txt || r=1
echo "155e04455267e2b659f2a9d27de7feb512638075fbcbb0f74676f78e413305cb  /o/pacvec.txt" | sha256sum -c - || r=1
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "UNITTEST PASS" || echo "UNITTEST FAIL"
exit $r
