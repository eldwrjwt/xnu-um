# Performance

Programs run directly on the CPU, so pure computing is as fast as on Linux. What costs time is each step into the kernel
and each new memory mapping.

## What costs time

| step | why |
|---|---|
| system call | the program's thread hands over to a virtual CPU and waits for it: two wake-ups in Linux |
| page fault | the same hand-over, and then a mapping call in the program's process |
| new process | a new Linux process is needed, and all mappings have to be made in it |
| opening and listing files | each lookup that XNU does not know yet is a call to Linux |
| drawing | macOS draws in software, so large changes of the screen need much CPU time |
| a busy host | when Linux takes a CPU away, everything that waits for that virtual CPU waits too |

What keeps these costs down:

- the ring engine: a system call does not stop the process as ptrace does;
- a jump in place of the system call instruction, so that no signal is needed;
- files and libraries mapped from Linux's page cache: no copy, and one page for all guests;
- many mappings in one call;
- waiting virtual CPUs that sleep in the host.

The fast mode removes the hand-over between two threads, but its isolation is weak. Its further switches leave more of
the memory work to Linux. See [architecture.md](architecture.md#fast-mode-experimental).

## Compared with Linux

About how many times longer the same C programs take in a guest, in the normal mode with three virtual CPUs. The factors
differ from machine to machine.

| group | factor |
|---|---|
| work like a compiler | 1.3 |
| system calls and wake-ups | 3.5 |
| small files | 3.8 |
| page faults | 5.1 |

## Rules for measuring

1. **Use a timing lane.** `XNU_UM_BOOT_TIMED=1 tools/bootslot.sh ...` gives the guest CPUs that no other job of this
   repo uses. `XNU_UM_BOOT_LANE=N` picks the lane. Lanes are not equally fast, so run everything you compare on the
   same one. For three or more virtual CPUs use `XNU_UM_BOOT_TIMED=wide`. The default lanes fit a machine with 16 CPUs;
   set `XNU_UM_LANE0_CPUS` and so on for another one.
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

### More CPUs must not be slower

Run this after every change to locks, slots or the memory code. `tests/bench/guest/manythreads.sh` runs the cases that
once made threads of one process wait for each other in the kernel. Boot it with the same kernel and the same host CPUs,
but with 4, 14 and 32 CPUs shown to macOS (`XNU_UM_ALLOW_CPUS`), and one of these twice. `tests/bench/cpuuse.py` beside
each boot records the CPU time that the host really spent; the guest's own figure is not that. Then
`tests/bench/scaling.py LOG LOG ...` compares the boots. It fails when more shown CPUs mean fewer operations, fewer
frames or longer frames, beyond the noise.
