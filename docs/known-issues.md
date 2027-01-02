# Known issues

Open bugs and known weaknesses of this tree: the fault, its effect, and a way around it where there is one.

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

- **A program can pretend to be stopped.** Each user thread reports its state in a slot that the program itself can
  write. A program made for it can write "stopped" and keep running. XNU then takes a page away from it that it can
  still use. Such a program can read a page that already belongs to another process, and change the memory of its child
  after a fork. `tests/skas/fstop_test.c` shows it. There is no way around it: run only programs you trust.
- **Our counters may show addresses to ordinary users.** `machdep.um.fault_log` needs root, and `machdep.um.native`
  leaves its addresses out for others. The other counters under `sysctl machdep.um` are not checked one by one.
- **The rewrite of the CPU number instruction has two gaps.** Code that reads the CPU number with the SIDT instruction
  is patched in memory. A page mapped straight from a host file is patched only if it passed the signature check.
  Unsigned code in such a page stays as it is and reads the host's CPU number (`machdep.um.dax_sidt_left_code` counts
  such pages, among the first 64 left unpatched). And the patch looks for a byte pattern, so a page that holds the same
  bytes by chance is still changed if it passed the check, or if it is not such a file page and is mapped executable.

### Fast mode

Isolation is weak by design. Guest programs, the kernel and the host program share one address space. A guest program
can read their memory. Protection keys stop accidental writes, but a program made for it can get around them. Without keys
(an older CPU, or a Linux that cannot deliver a signal while a key is closed) it can write as well. See
[architecture.md](architecture.md#isolation).

### The PCI slot

`--pci-slot` (off by default) runs a device program that you name. It is trusted for availability, not for memory:
it gets no guest memory, its memory BAR is only its own sealed memfd, and every answer it sends is checked. Its
doorbells are eventfds it hands over (checked to be eventfds), and they share their file description with it. A device
program made for it can fill such a counter and clear `O_NONBLOCK` on it; a virtual CPU's doorbell write then blocks,
with no time limit, and the guest hangs. There is no way around it: run only device programs you trust not to hang.

### Policy inside the guest

- With `KC=0` Apple's AMFI and Sandbox kexts are not loaded. Our stand-ins for them allow nearly everything.
- With `um_amfi_met=1` (off by default, macOS 27 test machines only) a service cannot tell a genuine XPC peer from any
  other program: every process counts as meeting every code requirement.
- System Integrity Protection is off in the guest (`um_csr=0x6f`).
- The `AUTOLOGIN=1` layer has a user with an empty password.

## Crashes and hangs

| fault | effect | way around |
|---|---|---|
| **Linux runs out of mappings.** Every separate mapping counts against `vm.max_map_count`. | At the limit a program is killed or the guest panics. Fast mode gives the mappings of XNU's own pages back before the limit, and a fault brings them again: the program goes on, only slower. A program whose private memory alone is in more pieces than three quarters of the limit is ended. | Set it to 1048576. The launcher refuses to start the desktop below 262144; `XNU_UM_LOW_MAPS=1` starts it anyway, at that risk. |
| **Copying a very big file of a lower layer.** The first change to such a file copies it whole when the disk cannot clone files (ext4). The virtual CPU takes no interrupts meanwhile. Found by reading. | About 10 s for a file of 1 GB. XNU can panic when another CPU waits that long for it; not seen so far. | Keep the run roots on xfs or btrfs with reflink. |
| **The compressor runs out of mappings.** Each compressed segment page is a host mapping of its own in the kernel process. | With much compressed memory the kernel process reaches `vm.max_map_count` and the guest panics (`kmem_map_phys` failed: -12). With Linux's usual 65530 a guest of 2 GiB got there while it was swapping 3 GiB in and out. | Set it to 1048576. In fast mode also `um_cfile=1`: the compressor's region is one mapping in the heap file. |
| **A virtual CPU does nothing.** In a few boots one virtual CPU is hardly used from the start. The cause is not known. | The guest runs, but slower. | `host/tests/vcpuexit.py LOG` finds such boots. Boot again. |
| **"Library missing".** A program that needs its own copy of the shared library region, for example after `chroot`, cannot get it. | The program stops. | None. See [hostfs.md](hostfs.md#limits). |
| **Very many mappings of one page.** The kernel holds its page table lock while it visits all of them. | Around a million mappings can bring the watchdog's report of a hold over 20 seconds (estimate). | None. |
| **A host timer during a stackshot.** With native threads (`um_shape_b`, fast mode) a stackshot or the debugger waits for threads in kernel code, but not for a host timer that enters the kernel on such a thread's slot. Found by reading. | The stackshot can show a moving thread. | None. |
| **Many programs that grow a little at the same moment with `um_hosted=1`.** After XNU ended a program for lack of memory it waits up to a second, and ends another one meanwhile only if that one has grown by 64 MiB. Seven or more that each grow by less can use up the last 384 MiB. Found by reading. | Linux ends a program itself, and the guest can stop | Give the container more memory |
| **A memory figure can be too high during a fork, with `um_hosted=1`.** A fork takes the program's memory back from Linux in steps. What another thread unmaps meanwhile stays in the program's footprint until that step is over. | For a moment, milliseconds in tests, the footprint and its peak can show memory that is gone. Limits that end a program look again first. | None needed. |
| **Memory figures are a little low on Linux before 6.2, with `um_hosted=1`.** There each running thread keeps its last page faults, about 64, out of Linux's own count. | A program's footprint and peak read up to about 256 KiB too low for each of its threads, and its memory limit takes effect that much later. | `um_hosted_quick=0` counts exactly, but makes giving memory back much slower. |
| **Protection keys in the fast mode on a new Linux.** The host tries at the start whether Linux can deliver a signal while a key is closed. The trial itself is tested, a guest with keys on after it is not. | Not known. | `XNU_UM_INPROC_PKU=0` turns keys off. |
| **The container's own memory limit with `um_hosted=1`.** XNU ends the largest program before the limit is reached. With the limit of a container this is covered by a unit test only, not by a whole guest. | If it fails, Linux ends a program itself, and the guest can stop. | Give the container more memory. |
| **`um_native_anon=1` with `um_native_demote=0` in the fast mode.** Both are test switches. Memory that becomes shared then keeps its window pages mapped. Found by reading. | A page can come back with old data. | Leave `um_native_demote` at 1 (default). |

## Files

The full list is in [hostfs.md](hostfs.md#limits). The most important:

- `fsync` in the guest starts writing on the host but does not wait for it. A power failure of the host can lose that
  data. Programs that use `F_FULLFSYNC` are safe.
- A program that writes to a file through a mapping while another one uses `write` on the same page can lose one of the
  two.
- When a file changes or shrinks, pages of it that a program locked with `mlock` are no longer locked when they come
  back. If another program has locked the same page meanwhile, a later `munlock` can take away its lock.
- With `um_fs_priv` (off by default): a truncate that would cut changed pages of a private mapping fails with `EIO`
  when these pages cannot be saved in 100 tries: the guest stays short of memory, or programs keep mapping the file
  private. A file of the overlay's lower layer is copied up already when it is opened for writing, also when it is then
  never written. When the host cannot open it for writing then (no space, no free descriptor) and a page-out of a
  mapped write copies it up later, a private mapping made before can show the old bytes for a moment.

## Hosts without memory limits

Where Linux does not offer the memory controller for cgroups, Docker drops `--memory` with only a warning. Builds then
have no cap, and `tools/bootslot.sh` cannot count how much running guests will still grow. It also counts that only
where Docker uses the systemd cgroup driver. How to check: [QUICKSTART.md](../QUICKSTART.md), section 1. A guest then
counts its own use against the launcher's cap (`XNU_UM_JOB_MB`, by default 80 % of the host's memory) and acts as it
would under the container's limit; its log says which limit counts.

A machine can also give less memory than it shows, through a limit above the container that no file seen from inside
tells: on a cloud machine a plain program was ended after it had taken about half of the memory the machine showed,
while `MemAvailable` still showed almost all the rest, and a guest was ended the same way before XNU acted. XNU cannot
see such a limit. Set `XNU_UM_JOB_MB` below it by hand.

## Swap as room

XNU counts Linux's free swap as memory that is still there, so that it ends no program while Linux could still swap.
Where the swap is zram, that swap is itself RAM; and a program in user space that ends others by swap use or memory
pressure (systemd-oomd, earlyoom) can end the guest before XNU acts.

## Large writes under a memory limit

Linux can end a program that writes a large file faster than the disk takes it, in a cgroup with a memory limit: nearly
all of the limit is then file data that is not on the disk yet, and the OOM killer runs. Seen on Linux 7.0 with a small
test program under 512 MiB without swap, on x86_64 and arm64, not each time (`host/tests/test_linuxmem.c` shows it). A
guest writes its files from the same cgroup as its memory, so it could be ended the same way; that has not been seen.

## Memory growth

These rise during use, and it is not known whether they level off. Restart the guest if it needs too much memory.

- files in the file window, and the file descriptors behind them;
- mappings of the host program, with the number of started processes.

## Speed

- `write` to a file whose pages are cached is slow. That is the price for keeping `write` and mappings consistent.
- Under load the host locks in `mem.c` and `dax.c` make virtual CPUs wait, because the kernel calls into them while it
  holds its page table lock.
- With native threads (`um_kb_user`, fast mode) a thread that computes without a pause keeps its old priority until it
  next waits or yields.
- The first login of a new root is slow; on a loaded host the Dock takes minutes to appear. A `warm` layer avoids it.
- When the host swaps, part of the screen can come late: a written screen page that Linux swaps out before the
  display asks for written pages is not reported as written. The display's slow safety pass then finds it, within one
  round over the screen (16 bands, one every half second).
- With `um_fs` (off by default): a file that programs read, write and map at the same time changes between XNU and Linux
  again and again, and a copy between the kernel and such a mapping takes the page map's lock once for each page.
- With `um_shm` (off by default): a task's memory figures (footprint, resident and internal memory) count what Linux
  has made for its shared memory as of the last pass, up to about a second ago. Peaks of programs that live less than
  a second are too low. A limit crossed only through such memory acts up to about a second late; through purgeable or
  tagged memory charged to its owner, at the owner's next charge of its own.

See [performance.md](performance.md).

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
