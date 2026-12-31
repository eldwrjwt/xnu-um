# Performance

Programs run directly on the CPU, so pure computing is as fast as on Linux. What costs time is each step into the kernel
and each new memory mapping.

All numbers were measured in December 2026 on one shared cloud machine (Xeon 8275CL, 16 CPUs, 31 GB, no GPU), in the
normal mode. Most are single runs or one pair of runs. Compare them only with numbers from the same machine and the same
setup.

## Current numbers

**Start** (December 2026)

| | time |
|---|---|
| text guest: root prompt | 10-50 s |
| text guest: boot of the standard test | 28-30 s (28-29 Dec) |
| login window | about 80 s |
| automatic login: Dock visible | 62 s (29 Dec) |
| automatic login: login complete | 103 s (29 Dec) |
| Terminal / Safari, opened again | 2.6 s / about 6 s (25-26 Dec) |

**Memory of the whole guest on the host** (`MEM=2G`)

| | |
|---|---|
| desktop, some minutes after login | 2.0-2.1 GiB (29 Dec) |
| desktop, highest point | 2.8-3.5 GiB |

**Compared with Linux on the same machine** (27 Dec, three virtual CPUs; how many times longer the same C program takes
in the guest, geometric mean of each group)

| group | factor |
|---|---|
| system calls and wake-ups | 3.5 |
| small files | 3.8 |
| work like a compiler | 1.3 |
| page faults | 5.1 |
| the same tests on a busy machine | 4.0 |

**Single steps**

| step | time |
|---|---|
| system call on Linux | 0.44 us |
| system call trapped with a signal, without the way to the kernel | about 2 us |
| empty system call with the ptrace engine | 25-31 us |
| new address space from the pool of prepared ones | about 4 us |
| mapping a file page: already known / own mapping / first time | 1.05 / 4.2 / 10.8 us (28 Dec) |

**Virtual CPUs.** Three instead of two made login 20% faster and first starts of programs 34-37% faster. A fourth gave
nothing more (24 Dec).

## Rules for measuring

1. **Use a timing lane.** `XNU_UM_BOOT_TIMED=1 tools/bootslot.sh ...` gives the guest CPUs that no other job of this
   repo uses. `XNU_UM_BOOT_LANE=N` picks the lane. Lanes differ by up to 20%, so run everything you compare on the same
   one. For three or more virtual CPUs use `XNU_UM_BOOT_TIMED=wide`. The default lanes fit a machine with 16 CPUs; set
   `XNU_UM_LANE0_CPUS` and so on for another one.
2. **Change one thing.** Same memory, same CPUs, same layers, same boot switches.
3. **Run in the order A B B A.** Times drift during a day. One pair proves only large differences.
4. **Let the guest settle.** A new root does a lot of work after its first login. Use a `warm` layer and wait at least
   90 seconds.
5. **Look at the load of the machine.** Other programs on it change every result.
6. **Check that the boot is valid:** exit code 0, no panic, and every virtual CPU worked (`host/tests/vcpuexit.py`).
7. **Measure memory too.** Count anonymous and shared memory of the container. A change that makes memory grow with time
   is a bug.

## Tools

| tool | use |
|---|---|
| `tools/bench/bench.sh N` | N boots with the standard tests; one JSON line per boot in `scratch/perf/results.jsonl` |
| `tools/bench/native.sh`, `score-native.sh` | the same tests on Linux |
| `tools/bench/score.py DIR...` | table of several runs side by side |
| `tools/bench/trends.py` | all results over time |
| `tools/bench/bootprof.py DIR` | phases of a boot |
| `tools/bench/applaunch.py DIR` | phases of a program start on the desktop |
| `tools/bench/memmon.py` | memory over time |
| `tools/bench/perfrec.py`, `flame.py` | sample the host program and the kernel; flame graph as one HTML page |

The programs that run in the guest are in `tests/bench`.

## What helped most

| change | why |
|---|---|
| ring instead of ptrace | no stop of the process for each system call |
| files and libraries mapped from Linux's cache | no copy, one page for all guests |
| many mappings in one call | one wake-up of the process instead of many |
| system call instruction replaced by a jump | no signal |
| waiting CPUs sleep in locks | the guest no longer stands still when Linux takes a CPU away |

A large part of the remaining time is the hand-over between two threads at each system call. The fast mode removes it
(see [architecture.md](architecture.md#fast-mode-experimental)). It has no numbers here because its kernel half is not
in this tree.
