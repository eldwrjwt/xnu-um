# Architecture

## The parts

```
 macOS programs     launchd, zsh, WindowServer, Safari ...   unmodified; run directly on the CPU
 -------------------------------------------------------------------------------------------------
 user processes     one Linux process per macOS address space      host/user/skas, host/user/sysrw
 -------------------------------------------------------------------------------------------------
 kernel image       Apple's XNU (Mach, BSD, IOKit)                 xnu/src, xnu/patches
                    our machine layer                              xnu/machine/um
                    our drivers, Apple's kexts                     drivers, Apple's kernel collection
 ---------------------------- struct um_hostops (include/um/hostops.h) ---------------------------
 host program       loader, CPUs, memory, devices                  host
 -------------------------------------------------------------------------------------------------
 Linux
```

- **The kernel image** is a Mach-O file built from Apple's XNU (xnu-12377.121.6). It is not a Linux program and calls no
  Linux function. Where XNU expects hardware (page tables, interrupt controller, clock), our machine layer asks the host
  instead.
- **The host program** `xnu-um` is an ordinary Linux program. It loads the kernel image into its own address space,
  links it to Apple's kexts and ours, and starts it.
- **The interface** is one table of functions, `struct um_hostops`. It is the only connection. See
  [interface.md](interface.md).
- **macOS programs** for x86_64 are not translated or emulated. Their code runs on the CPU in Linux processes ("stubs")
  whose memory the kernel sets up page by page.

Two rules shape the design. The Linux kernel does the work wherever it can, and data is shared instead of copied. For
example, a page of a macOS library is one page in Linux's file cache, mapped by every guest and every process that uses
it.

## Memory

Guest memory is one Linux memory file (memfd). The host program maps all of it; a user process maps the pages XNU gives
it.

| address (x86_64) | use |
|---|---|
| guest physical 0x800000000 and up | guest memory, then the windows below |
| 0x00ff80000000 to 0x018000000000 | kernel window in the host program: kexts, kernel image at 0x010000000000, kernel heap |
| 0x7fffffe00000 | macOS commpage in every user process |
| 0x7fffffe02000 and up | our own small code and mailbox in every user process, not visible to XNU as memory of the task |

Two windows follow guest memory in the guest-physical address space:

- **File window (DAX).** A page of a host file gets a guest-physical address without being copied into guest memory. XNU
  maps it like normal memory, read-only; the host maps the file itself. Programs and libraries use it.
- **Slide window.** Pages of the shared library cache that must be changed at load time (their pointers are moved) are
  kept once for all processes, 512 MiB of address space by default.

XNU's physical map (`xnu/machine/um/x86_64/memory/um_pmap.c`) keeps its own page tables as data. It does not feed them
to the CPU. It turns changes into `mmap`, `mprotect` and `munmap` calls in the user process, many at a time
(`as_batch`). Kernel memory that is mapped page by page is filled in when it is first touched.

Memory that XNU frees goes back to Linux: about every 5 seconds the kernel reports free pages and the host punches holes
in the memory file. Page tables of idle processes are trimmed after 10 seconds and rarely used mappings after 60.

## CPUs and interrupts

Each virtual CPU is one Linux thread. XNU's scheduler runs on these threads and switches between kernel threads by
itself; Linux does not know them. An idle CPU sleeps in a futex.

An interrupt is a bit in a word that the CPU shares with the host. This is how one travels:

1. A timer, a device or another CPU sets the bit and wakes the thread: by futex if it is idle, else by a signal.
2. If the thread is in kernel code and interrupts are on, the signal handler changes the saved registers so that the
   thread enters our trampoline when the handler returns. If interrupts are off, the bit stays set, and XNU looks at it
   when it turns them on. If the thread is in host code, the signal is sent again 1 ms later.
3. The trampoline saves all registers on the kernel thread's own stack and calls XNU's interrupt entry. This is no
   longer signal context, so XNU may switch threads there.
4. If a user program was running on that CPU, `uthread_run` returns "interrupted" and XNU continues from there.

A page fault in kernel code takes the same way: Linux raises SIGSEGV, the handler sends the thread to a trampoline, and
XNU's `vm_fault` runs on the kernel stack.

## Running user code: the normal mode

Each macOS address space is one Linux process, and each running macOS thread uses a thread of it. A virtual CPU that
wants to run a user thread calls `uthread_run` and waits until that thread traps. There are two engines:

- **ring** (the launcher's choice): thread and virtual CPU exchange registers through a shared memory slot and wake each
  other with futexes. Both wait a few microseconds actively before they sleep.
- **ptrace**: the classic way, slower. The host falls back to it when user FSGSBASE is missing, and uses it for the
  threads of a process beyond the 124 slots.

**A system call**

1. The program runs `syscall`. A seccomp filter of the process forbids every system call, so Linux delivers SIGSYS
   instead. The most used calls do not even trap: in libsystem_kernel the instruction is replaced, in memory only, by a
   jump to our code ("syscall rewrite").
2. Our code stores the registers in the slot and wakes the virtual CPU.
3. `uthread_run` returns to the machine layer. It checks the registers, fills XNU's saved state and calls XNU's normal
   system call entry (`xnu/machine/um/x86_64/trap`).
4. XNU does the work. It may block the thread and run others on this CPU.
5. The next `uthread_run` for this thread writes the results into the slot, and the program continues.

**A page fault** starts with SIGSEGV instead of SIGSYS. XNU's `vm_fault` finds the page: zero-filled, copied, or a page
of the file window. The physical map queues the mapping, the user process carries it out with `mmap`, and the
instruction runs again. No thread runs user code before the result of its queued mapping work was read.

New processes come from a small helper process (the zygote), which forks quickly because it is nearly empty. Two address
spaces are kept ready.

## Fast mode (experimental)

In the normal mode every system call needs two thread switches. The fast mode avoids them: kernel and host program are
mapped into every guest process, and a program enters the kernel by a stack switch in its own thread. Threads of macOS
are then real Linux threads.

`FAST=1 tools/run-macos.sh` starts a guest in it; it is off by default. The launcher then takes the host program
`host/build/x86_64/fast/xnu-um` (`FAST_HOSTBIN` names another), prints a warning about the isolation, and sets:

| | |
|---|---|
| `um_shape_b=2 um_inproc=1 um_kb_user=*` | the mode itself, for all programs; in the host `XNU_UM_SHAPE_B=1` and `XNU_UM_INPROC=1` |
| `um_heapf=3` | the kernel's heap in one host file |
| `um_sysrw=1` | system calls of `libsystem_kernel` enter the kernel without a signal; in the host `XNU_UM_INPROC_SYSRW=1` |
| `um_kb_keep=1 um_kb_light=1 um_spin_yield=1` | fewer hand-overs of CPU slots, shorter waits on a CPU |
| `um_hosted=1` | programs' private memory belongs to Linux, see [below](#memory-that-linux-owns) |
| `um_lock_one=1 um_lock_sleep=50 um_enter_share=1` | a wait for the page map lock, or to write to a read/write lock, sleeps instead of spinning on many CPUs at once |
| `um_pvlock=0 um_ip_prewait=1` | the kernel's defaults, named so that they stay |
| `XNU_UM_GSBASE_INSN=1 XNU_UM_SLOT_WAKE1=1` | the host sets the CPU base with an instruction, and wakes threads that wait for a CPU slot one at a time |

A boot-arg given as an extra argument, or a variable given in the environment, wins over these. Values that turn the
mode itself off are refused, and so are:

- arm64 hosts: the host program is there, the kernel's part is not ([arm64.md](arm64.md));
- `NET=1`: the fast host program has no network;
- an engine other than ring, a missing fast host program, and a kernel without the mode.

Other limits: text guests are tested; the macOS 26 desktop starts and logs in, but has had few runs. The mode can be
combined with `OS27=1`, but macOS 27 has not been started with `um_hosted=1` and the new lock waits yet.

The host half is `host/user/fast`. `make -C host` builds it with the rest, `make -C host fast` alone.

| | normal mode | fast mode |
|---|---|---|
| user code runs | in a separate process, all system calls blocked | in a process that also maps kernel and host |
| entering the kernel | shared slot and wake-up of another thread | stack switch in the same thread |
| isolation | process boundary | weak, see below |
| state | default | experimental, off by default |

### Memory that Linux owns

Normally XNU hands out every page of a program's memory, also in fast mode. The switches below leave that to Linux: XNU
keeps the map entry with its rights and limits, and Linux makes the page at the first touch. When XNU needs such a page
itself, for example to share or copy it, it takes it back first. A page has one owner at a time. All switches are kernel
boot-args, and all but the last need fast mode. `FAST=1` sets `um_hosted=1`; the others are off by default.

| switch | what Linux owns | needs also |
|---|---|---|
| `um_hosted=1` | private anonymous memory; `um_hosted_fork=1` lets Linux copy it at a fork | |
| `um_hand=1` | written private copies of data pages of the shared library cache | `um_hosted=1` |
| `um_shm=1` | shared anonymous memory, memory entries and purgeable memory | `um_hosted=1` |
| `um_fs=1`, `um_fs_ro=1` | shared mappings of unsigned files on UMHostFS: writable ones, read-only ones | |
| `um_fs_priv=1` | private writable mappings of such files | `um_hosted=1` |
| `um_native_anon=1` | some anonymous memory (small malloc zones, stacks): whole ranges of one host file that Linux fills; works in the normal mode too | `um_native_demote` left at 1 |

With `um_hosted=1` Linux alone manages a program's private memory, from the moment the program asks for it. It is not
part of `MEM`: that is the memory XNU itself manages, and this comes on top, up to what the container or the machine
has. XNU does not compress it, and memory pressure in the guest does not see it. It goes back to Linux when the program
frees it, unmaps it or ends, and the memory figures of a program show what Linux really holds. The launcher lets the
container use 80 % of the host's memory; `XNU_UM_JOB_MB` sets another cap in MiB, but never less than `MEM` and its
fixed extra. Where the container gets no memory limit (Linux without the memory controller for cgroups), XNU counts
its own use against that cap itself: the private memory of the container's processes and the blocks of its memory
files. With `um_room=1` XNU acts in steps as that memory runs low, by what is left under the container's limit or
on the machine: below 1536 MiB it drops unused pages of files and gives them to Linux, below 1024 MiB programs get
macOS's memory warning, below 640 MiB the critical one, and macOS ends idle programs as on a Mac. Always, when less than
384 MiB is left, XNU first gives Linux its own free pages that Linux still holds, at once and as fast as Linux takes
them, and ends nobody while by its count at least 8 MiB of them are left, unless less than 96 MiB is left and it does
not grow. Then it ends the program that holds the most of it, as macOS does when memory runs out, and logs its name and
size. If memory gets less still while that program's comes back, the next one is the program that has grown the most
since then. `launchd` and programs with less than 64 MiB are never chosen.

Files and pages with a code signature always stay with XNU. `um_ip_reuse=1` belongs to the same work: a finished host
process is cleaned, checked and used again for the next program. A program whose rights changed at its start always gets
a process that no other program had. None of these switches makes the weak isolation of fast mode better.

## Isolation

**Normal mode.** A macOS program cannot make Linux system calls: the filter blocks them all except the few our own code
needs in its slot. It sees only its own pages. The slot can be written by the program, so the host treats everything in
it as untrusted: it reads each value once and checks it. A bad value is meant to end that process only. One hole is
known and open: a program can pretend to be stopped and then reach memory of another process (see
[known-issues.md](known-issues.md#normal-mode)).

The host program itself runs as your user in a container without network. The launcher starts that container with
`SYS_PTRACE` allowed and without Docker's own seccomp profile, so the container is a weaker wall than usual. No outside
party has reviewed this design. Do not run untrusted programs in this mode either.

**Fast mode.** Isolation is weak. Guest code shares its address space with the kernel and the host program. It can read
their memory. With protection keys in the CPU, accidental writes are stopped (the log says whether keys are on; the host
tries at the start whether Linux can deliver a signal while a key is closed, and does without them if not), but a program made
for it can get around that; without keys it can write too. Do not run untrusted programs in it.

Between macOS programs, XNU's own rules hold (users, code signing, sandbox), with the limits listed in
[known-issues.md](known-issues.md).

## Locks

XNU's own locks work unchanged, with one addition: a virtual CPU that waits for a lock whose holder is not running can
sleep in the host (`um_pvlock=1`, given by the launcher with the ring engine). Without it a guest can stand still while
Linux keeps the holder off the CPU. It must not be combined with the fast mode; the launcher refuses that.

A thread that waits for a mutex spins first, as long as the holder runs, and then sleeps. With native threads
(`um_shape_b`) the holder can be on any CPU slot, and the longest spin goes by the number of CPUs shown to macOS.
`kern.high_mutex_spin_abs` sets another one, in nanoseconds.

| lock | protects | rule |
|---|---|---|
| `um_pmap_lock` (kernel) | all physical maps | one reader-writer spin lock for the machine, held with interrupts off; a watchdog reports holds over 20 s |
| address space lock (host, per process) | order of mapping work in one process | batches of one process run one after another |
| `g_lock` in `host/mem/mem.c` | kernel mappings and physical ranges | taken inside `kmem_*` calls, which the kernel makes under its pmap lock |
| `g_nat_lock` in `host/mem/mem.c` | free ranges of the native window | taken inside `nat_alloc` and `nat_free` |
| `g_lk` in `host/mem/dax.c` | file window | taken for file mappings, also from below the pmap lock |

A host function must never call back into the kernel while it holds one of its locks.

## Devices and files

- **Files:** UMHostFS in the kernel turns file operations into calls on a host folder. See [hostfs.md](hostfs.md).
- **Screen, keyboard, mouse:** a frame buffer in shared memory and an event ring. See [display.md](display.md).
- **Network:** a frame ring to a user-mode NAT (libslirp), off by default. See [drivers.md](drivers.md).
- **SMC:** hands the user's key to Apple's own kext, `OSK=1`.
- **PCI slot:** one PCI device played by a separate program that you name, off by default. See
  [pci-slot.md](pci-slot.md).
- **Apple's kexts:** the host reads them from Apple's kernel collection, binds them to our kernel by symbol and passes
  them on as already loaded (`host/loader/kc.c`, `kext.c`).

## Start of a guest

1. `tools/run-macos.sh` puts the root together from layers and starts the container.
2. The host program reserves the kernel window, makes guest memory, installs its modules, loads kernel and kexts and
   calls `um_kernel_entry` on the first CPU thread.
3. The machine layer builds the boot arguments and a small device tree, then runs XNU's normal start.
4. `rd=hostfs` makes XNU mount the host folder as root. XNU starts `/sbin/launchd`, and from there on it is macOS.
