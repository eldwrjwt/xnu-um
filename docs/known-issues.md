# Known issues

Open bugs and known weaknesses of this tree. Dates say when something was seen or read in the code. "By reading" means
it follows from the source and was not shown by a test.

## Security limits

**Do not run programs you do not trust in a guest.** xnu-um is a research project. No outside party has reviewed it, and
the points below are open.

### The container

`tools/run-macos.sh` starts the guest in a Docker container as your own user, without network unless you ask for it
(`NET=1`). It is a weaker wall than a usual container:

- `SYS_PTRACE` is allowed. The ptrace engine needs it.
- Docker's seccomp profile is off (`seccomp=unconfined`), so more of Linux can be attacked from inside.
- `$WORK` is mounted at `/k` with write access. A guest that takes over the host program can therefore change
  everything in `$WORK`, including the sources and the macOS root. `K_RO=1` mounts it read-only.

### Normal mode

- **A program can pretend to be stopped (shown by a test, 26 Dec 2026).** Each user thread reports its state in a slot
  that the program itself can write. A program made for it can write "stopped" and keep running. XNU then takes a page
  away from it that it can still use. In the test such a program read a page that already belonged to another process
  (20 of 20 rounds), and changed the memory of its child after a fork (at least 19 of 20). `tests/skas/fstop_test.c`
  shows it. The fix is not in this tree.
- **Our counters may show addresses to ordinary users.** `machdep.um.fault_log` needs root, and `machdep.um.native`
  leaves its addresses out for others. The other counters under `sysctl machdep.um` were not checked one by one.
- **The rewrite of the CPU number instruction has two gaps.** Code that reads the CPU number with the SIDT instruction
  is patched in memory. A page mapped straight from a host file is patched only if it passed the signature check.
  Unsigned code in such a page stays as it is and reads the host's CPU number (`machdep.um.dax_sidt_left_code` counts
  such pages, among the first 64 left unpatched). And the patch looks for a byte pattern, so a page that holds the same
  bytes by chance is still changed if it passed the check, or if it is not such a file page and is mapped executable.

### Fast mode

Isolation is weak by design. Guest programs, the kernel and the host program share one address space. A guest program
can read their memory. Protection keys stop accidental writes, but a program made for it can get around them. On a CPU
without them it can write as well. See [architecture.md](architecture.md#isolation).

The points below are open. The first three have to be closed before fast mode is the default.

- **A thread that never blocks keeps its priority.** XNU lowers the priority of a thread that uses much CPU. For a thread
  that runs on its own Linux thread this accounting is missing.
- **A thread created from outside while a program changes over (by reading).** A program that starts in the normal way is
  moved into fast mode while it has one thread. If another program creates and starts a thread in it in the few
  milliseconds between that check and the change, that thread can lose its host thread and the program ends.
- **A user thread bound to a processor (by reading).** Such a thread is not given a Linux thread of its own, but in fast mode
  it can run nowhere else.
- **A wrong kernel access after an unmap can go unnoticed.** Kernel memory that was removed is unmapped at once in the
  process that did it, and in the others before its address is used again. The physical page may have a new owner earlier. A
  kernel bug that uses the old address then reads or writes that page instead of stopping with a fault. `um_ip_lazy=0`
  unmaps at once everywhere, to look for such a bug.

### Policy inside the guest

- With `KC=0` Apple's AMFI and Sandbox kexts are not loaded. Our stand-ins for them allow nearly everything.
- System Integrity Protection is off in the guest (`um_csr=0x6f`).
- The `AUTOLOGIN=1` layer has a user with an empty password.

## Crashes and hangs

| problem | what is known |
|---|---|
| **Kernel panic with locked file pages** | A program that locks (`mlock`) pages of a file mapped through the file window can panic the kernel (seen in tests, December 2026). A fix exists and is not merged. |
| **Panic when Linux runs out of mappings** | Every separate mapping counts against `vm.max_map_count`. At the limit the guest panics. The launcher refuses to start the desktop below 262144; use 1048576. |
| **A virtual CPU that does nothing** | In 22 of 1144 boot logs (23-26 Dec) one virtual CPU was hardly used from the start. The guest runs, but slower. The cause is not known. `host/tests/vcpuexit.py LOG` finds such boots. |
| **A program stops with "Library missing"** | A program that needs its own copy of the shared library region, for example after `chroot`, cannot get it and stops (30 Dec). See [hostfs.md](hostfs.md#limits). |
| **Watchdog on the page table lock** | The kernel reports a hold of more than 20 seconds. One page that is mapped at more than about a million addresses could reach that (estimate). |
| **A timer on a slot during a stackshot (by reading)** | Native threads (`um_shape_b`) only, off by default. A stackshot or the debugger waits for native threads in kernel code, but not for a host timer that enters the kernel on such a thread's slot. To be closed before fast mode is the default. |
| **Early desktop crashes with exit code 139** | Seen on 23 and 24 Dec, not since. Never explained. |

## Files

The full list is in [hostfs.md](hostfs.md#limits). The two that can lose data:

- `fsync` in the guest starts writing on the host but does not wait for it. A power failure of the host can lose that
  data.
- A program that writes to a file through a mapping while another one uses `write` on the same page can lose one of the
  two.

## Memory growth

These rise during use. It is not shown whether they level off.

- Files in the file window and the file descriptors behind them: 976, 1218 and 1916 live files at three points of one
  desktop run (December 2026).
- Mappings of the host program: from 3688 to 5007 during about 11,000 process starts.
- The kernel's count of `proc_task` elements wanders between about 122 and 173 without a clear direction.

## Speed

- `write` to a file whose pages are cached takes 177-221 us; before 28 Dec 2026 it took 28-33 us. This is the price of
  a fix that keeps `write` and mappings consistent.
- Under load the host locks in `mem.c` and `dax.c` make virtual CPUs wait, because the kernel calls into them while it
  holds its page table lock.
- The first login of a new root is slow. On a loaded host the Dock took minutes to appear (24 Dec).

Numbers are in [performance.md](performance.md).

## macOS features

| feature | state |
|---|---|
| hardware graphics (Metal) | none. macOS draws in software. |
| sleep, sound, Bluetooth, camera | none |
| iMessage, FaceTime, push services | switched off with `LEAN=1` (default), not tested without |
| software update | the service is present because Safari needs it; automatic checks are off. Updating the guest is not supported. |
| shared library caches with slide format 5 on x86_64 | written, never tested |
| cryptography without Apple's corecrypto source | many algorithms are missing. The kernel faults if macOS asks for one of them. See [drivers.md](drivers.md#corecrypto). |

## The project

- A kernel image linked with Apple's corecrypto must not be passed on. See [drivers.md](drivers.md#corecrypto).
