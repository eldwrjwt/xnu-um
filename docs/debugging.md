# Debugging

Start with the log: the launcher prints everything the host program and the kernel write, and `EXIT=N` at the end.

## Exit codes of the host program

| code | meaning |
|---|---|
| 0 | the guest shut down |
| 2 | bad option or file |
| 75 | the kernel or a kext file was changed while the guest used it |
| 124 | stopped by the time limit |
| 132 | illegal instruction, for example a kernel trap that XNU did not accept |
| 134 | kernel panic. The reason and the names of the callers stand above. |
| 137 | killed, usually by the memory limit of the container |
| 139 | crash of the host program |

A panic or crash prints the registers and the call chain through host program, kernel and kexts.

## The guest hangs

1. Send `SIGUSR2` to the `xnu-um` process. It prints where each virtual CPU is. With `XNU_UM_DUMP_ON_TERM=1` the time
   limit does the same.
2. Boot with `DEBUG=1`: a list of processes every 60 seconds, a list of all kernel threads when nothing has run for
   60 seconds, and a record of every wait of over a second for something that another thread has: lines with
   `xnu-um stall:` name the waiter, the lock, its owner and both kernel call chains.
3. `python3 -I host/tests/vcpuexit.py LOG` tells whether a virtual CPU never worked (see
   [known-issues.md](known-issues.md)).
4. In fast mode a line `waits N ms for the helper of process P` means that P was to change its mappings for another
   process and did not answer within a second. It says what P's helper thread does and who has P's map lock. Without
   the line no such wait was over a second. At most 32 are printed; the count is in the statistics at the end.
5. The kernel itself reports a hold of its page table lock over 20 seconds.

## A program fails

Pass boot switches as extra arguments: `tools/run-macos.sh um_ufault_log=20`.

| switch | effect |
|---|---|
| `um_ufault_log=N` | print the first N crashes of programs: process, address, instruction |
| `um_sctrace=NAME` | log failed system calls of this program; `um_sctrace_all=1` all of them |
| `um_cs_log=1` | log decisions of the code signing checks |
| `um_pslog=N` | list all processes every N seconds |
| `um_stall=MS` | print each wait of over MS milliseconds for a lock, a page, memory, a CPU or a reply, and who owes it; with it, or when a native thread waits that long for a CPU slot, every thread that is in the kernel: its state in Linux, the map call it is in, its call chain. The lines hold kernel addresses. |
| `um_hangdump=N` | list all threads after N idle seconds |
| `um_pslog_cpu=1` | with `um_pslog`: also the CPU time of each process |
| `um_pslog_who=NAME,NAME` | with `um_pslog`: also each thread of these programs with its kernel stack. The lines hold kernel addresses. |
| `um_nofilelog=1` | log files that a program asked for and that do not exist |
| `um_iokitlog=1` | log each new IOKit open, selector call and failed search with its answer |
| `um_fwatch=NAME` | count the page faults of this program by kind |

The usual tools of macOS work as well: `log show`, `sample`, crash reports in `/Library/Logs/DiagnosticReports`.

## Settings of the host program

The launcher passes on the first four. For the others write a small script that sets the variable and starts
`xnu-um "$@"`, and name it with `HOSTBIN`.

| variable | effect |
|---|---|
| `XNU_UM_HOSTFS_TRACE_ERR=1`, `..._TRACE_SEALED=1`, `..._OPSTATS=N` | see [hostfs.md](hostfs.md#settings-for-debugging) |
| `XNU_UM_SKAS_STATS=1` | counts and times of system calls, faults and mapping calls |
| `XNU_UM_SKAS_RUN=ptrace` | use the slower engine, to see whether a fault comes from the ring |
| `HOST_CORE=1` | allow core dumps of the host program. They contain guest memory: treat them as private. |
| `XNU_UM_SKAS_CHECK=N` | compare the mappings of each process with what the kernel asked for; very slow |
| `XNU_UM_MEMSTAT=-` | at the end print where the memory went |
| `XNU_UM_HOSTFS_TRACE_LOOKUP=FILE` | log each file lookup |

## In the running guest

`sysctl machdep.um` shows about 100 counters. Useful ones: `stats` (faults and mapping calls), `pmlock` (waits for
the page table lock), `freerep` (memory given back), `dax_pagers` and `dax_freed` (files in the file window),
`taskdump_pid` and `taskdump` (threads of one process). With `um_framedone=1` root can read
`framedone`: the frames WindowServer drew and how many of them the host was told of. Test builds also have
`framedone_log`, the last 16384 events, for `tools/bench/framedone.py FILE`.

## Tools without a boot

| command | effect |
|---|---|
| `host/build/x86_64/umld-inspect FILE` | show segments and fixups of a Mach-O file; `--load` also loads it, `--sym NAME` finds a symbol |
| `host/build/x86_64/umld-kextlink --kernel K --kext-dir DIR ID` | link a kext and list missing symbols |
| `xnu/build/build.sh info` | segments and number of stubs of the kernel image |

To try a kernel change without touching the shared image, link with `UM_LINK_WORK=DIR` and `UM_LINK_IMAGE=FILE` and
boot with `KERNEL=FILE`.

## Driving the console by script

`tests/tty/drive.py --pty SCRIPT -- COMMAND` runs a guest with `SHELL=1`, types text and waits for answers. The
commands of the script are explained at its top.
