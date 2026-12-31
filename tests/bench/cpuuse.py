#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""cpuuse.py CONTAINER LOG: the CPU time that each case of guest/manythreads.sh really costs the host.

Start it when the container of the boot runs; it ends with the container. Once a second it reads the container's own
CPU time from its cgroup and how many results LOG has. At the end it writes "NAME PROCS-THREADS SECONDS CPU_SECONDS"
for each case into LOG.cpu, which scaling.py shows. The guest's own figures (user, sys) count time in which Linux ran
something else, so they are no CPU time."""
import re
import subprocess
import sys
import time


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    cid = subprocess.run(["docker", "ps", "--no-trunc", "-q", "-f", "name=^%s$" % sys.argv[1]], capture_output=True,
                         text=True, check=True).stdout.strip()
    if not cid:
        sys.exit("no such container")
    stat = "/sys/fs/cgroup/system.slice/docker-%s.scope/cpu.stat" % cid
    seen = {}               # results so far: (time, CPU time) at its first and last sample
    cases = []
    while True:
        try:
            with open(stat) as f:
                use = int(re.search(r"^usage_usec (\d+)", f.read(), re.M).group(1)) / 1e6
        except OSError:
            break
        try:
            with open(sys.argv[2], errors="replace") as f:
                cases = re.findall(r"@@MT r (\w+) procs (\d+) threads (\d+)", f.read())
        except OSError:
            pass
        now = (time.monotonic(), use)
        seen[len(cases)] = (seen.get(len(cases), (now, now))[0], now)
        time.sleep(1)
    with open(sys.argv[2] + ".cpu", "w") as f:
        for i, c in enumerate(cases):
            if i in seen:
                a, b = seen[i]
                f.write("%s %s-%s %.0f %.1f\n" % (*c, b[0] - a[0], b[1] - a[1]))


if __name__ == "__main__":
    main()
