# Changes to Apple's kernel

The kernel is XNU 12377.121.6 as Apple published it (the kernel of macOS 26), in the configuration DEVELOPMENT. We
change it in three ways:

| way | where | size |
|---|---|---|
| patches to Apple's files | `xnu/patches/um`, `xnu/patches/unixnu`, and a few edits in `xnu/build/prepare-src.sh` | about 76 files; almost only added lines |
| replaced files: our version takes the place of an Apple object | `xnu/machine/um` | the machine layer |
| added code | `xnu/machine/um`, `drivers`, `xnu/stubs` | drivers, stand-ins, stubs |

Prefer the machine layer. Patch Apple's file only where a field or a call is needed in the middle of it.

## How it fits together

1. `prepare-src.sh` takes Apple's source, adds the headers in `patches/overlay`, and applies the patches in the order
   of `patches/series`. It records each patch with its checksum. If a patch changed later, it stops: unpack the source
   again.
2. `compile.sh` builds Apple's objects with Apple's own Makefiles and a clang that knows XNU's allocation types.
3. `link.sh` compiles our sources and links everything.

**Replacing an object.** If one of our files defines a symbol that an Apple object also defines, `link.sh` leaves
Apple's object out. So a replacement must provide everything the old object provided. Whatever is missing becomes a stub
that panics with its own name (`xnu/stubs/generated`). Objects that can never work here, such as real page table code,
are listed in `xnu/config/exclude-x86_64.txt`.

**Wrappers.** Most replacements are small. A file `um_w_NAME.c` includes Apple's source with `#include "src/..."` and
changes only one or two functions around it. A new XNU version then needs little work.

**Component line.** The first 40 lines of each of our sources name the part of XNU it belongs to: `UM-COMPONENT: osfmk`
(or `bsd`, `iokit`, `libkern`, `pexpert`, `security`, `kext`). `um-cc.py` compiles it with the flags of that
part.

**Privileged instructions.** A user process cannot execute them. The link scans the finished image and stops when it
finds one outside the reviewed list `xnu/config/priv-allow-*.txt`. Most disappear because `proc_reg.h` calls our
functions instead. After an edit of `um_proc_reg.h` run `build.sh compile`: every object includes it. `link.sh`
checks this.

**Generated files** are in `xnu/machine/um/x86_64/generated`. Change the generator in `xnu/machine/um/tools`, not the
file. `compile.sh` compares them.

**The image** is a Mach-O dynamic library at 0x10000000000. It imports nothing. The loader enters it at
`um_kernel_entry` with `struct um_hostops` and `struct um_boot_info`.

## The machine layer

| folder of `xnu/machine/um` | content |
|---|---|
| `start`, `x86_64/start` | entry, boot arguments, device tree, first memory map, hand-over of the kexts |
| `x86_64/trap` | system calls, faults and interrupts from the host into XNU; copies from and to user memory; CPU number instruction |
| `x86_64/memory`, `memory` | physical map, file window, slide window, giving memory back |
| `x86_64/locks` | locks that let a waiting virtual CPU sleep |
| `x86_64/cpu`, `cpu` | CPU data, CPUID and registers, start of more CPUs, clock |
| `x86_64/a64` | arm64 programs run by the translator: start, second shared region, names of the machine; see [macos27.md](macos27.md) |
| `devices`, `x86_64/devices` | console and serial port |
| `policy` | stand-ins for AMFI, Sandbox, quarantine, message filter; software AES and hashes |
| `debug`, `x86_64/debug` | sysctls and logs |
| `wrap`, `x86_64/wrap` | wrappers around Apple's sources |
| `arm64` | the start of an arm64 machine layer, see [arm64.md](arm64.md) |
| `tests` | unit tests that run on Linux: `make -C xnu/machine/um/tests run` |

## The patches by subject

### Memory placement and page faults (about half of all lines)

Files: `vm_resident.c`, `vm_fault.c`, `vm_kern.c`, `zalloc.c`.

Linux needs one mapping entry for each separate piece of memory, and each `mmap` call is expensive. XNU normally takes
free pages from anywhere. The patches keep neighbours together, so that one call maps many pages:

- free pages are taken in rising order;
- kernel memory and anonymous user memory are filled from 64 KiB chunks (`um_kchunk`, `um_uchunk`);
- a fault on a file maps the present neighbours as well (`um_dax_fault_around`), in the in-process mode only those that
  no signature check could object to;
- when a program writes to a page it shares after a fork, the shared page stays mapped in the other processes if that is
  safe (`um_cow_priv`, set by the launcher). XNU normally unmaps it everywhere, which costs one host call per process.

### Shared library cache

Files: `vm_shared_region.c`, `vm_shared_region_pager.c`, `vm_unix.c`.

Pages of the cache whose pointers must be moved are kept once in the slide window and not once per process. The move
distance can be fixed, so that several guests share them (`um_slide_fixed`).

### Kernel addresses

Files: `vm_param.h`, `kalloc.c`, `zalloc.c`, `smr_hash.h`, `OSCollectionIterator.cpp`.

XNU expects its addresses in the upper half, with the top bits set. A Linux process has only the lower half. The patches
change the kernel's address range and the places that pack a pointer into fewer bits.

### Start

- `bsd_init.c` registers UMHostFS.
- `IOService.cpp` accepts a root file system without a disk.
- `bootargs.c`, `debug.c`, `kcformat.c`: our boot settings, the costly checks of the development kernel off.

### Behaviour

| patch | why |
|---|---|
| `vfs-cache-enter-if-gen` | a slow lookup could enter a name that was removed or created in the meantime |
| `vm-upl-err-free` | data written to a page could be lost when an earlier read of it had failed |
| `vm-user-chunks-zero-guard` | a reused page could hold data that a killed program wrote late |
| `vm-balance-inactive-age` | skip the "was this page used" check while memory is plentiful; here it costs a host call and a fault |
| `work-interval-priv-shipped-rule` | the rule of the released macOS kernel, which differs from the published source; without it programs stopped at the first scroll |
| `vnode-cap` | at most 24576 files in memory, because each can cost a file descriptor on the host |
| `osserialize-kalloc` | cheaper memory for property lists; buffers grow by doubling |
| `vm-page-range-info-resident` | a cheap way to ask which neighbour pages are present |
| `vm-region-short-shared` | programs that ask about the same shared memory (`mach_vm_region_recurse`, short form) no longer wait for each other |
| `vm-room-steps` | with `um_room=1` the page-out thread also drops unused pages of files when the host is short of memory, and the host's shortage counts in macOS's memory warnings |
| `vm-enter-late-object` | with `um_hosted=1` a new private mapping gets its memory after the map is unlocked, so other threads of the program can map and unmap meanwhile |

### macOS 27 and arm64 programs

`cs-16k-hash`, `a64-shared-region`, `a64-exec`, `a64-16k-addresses`, `a64-exec-static`, `a64-memadd`, `os27-syscalls`,
`os27-spawn-lockdown` and `os27-kevent-pager`. They are the calls into `x86_64/a64` and what has to stand inside XNU's
own functions. All are off by default; see [macos27.md](macos27.md).

### Logs

`log-missing-files` and `log-iokit`: see [debugging.md](debugging.md). Off by default.

### Build on Linux

21 files with one to twelve changed lines each, partly taken from [UniXNU](https://github.com/UniXNU/UniXNU). They do
not change the kernel. The headers in `patches/overlay` replace TrustCache headers that Apple's published source leaves
out. Origins and checksums: `xnu/patches/SOURCES.md`.

## Boot switches

The kernel reads about 160 switches of ours, mostly `um_*`. Pass them to the launcher as extra arguments. The ones you
are most likely to need:

| switch | default | effect |
|---|---|---|
| `um_dax` | 1 | map files from the file window |
| `um_slide` | 1 | keep moved library pages in the slide window |
| `um_free_report` | 5 | seconds between giving free pages back; 0 = never |
| `um_pmap_defer` | 1 | collect mapping calls |
| `um_klazy`, `um_kchunk` | 64 KiB | chunk sizes of kernel memory |
| `um_inproc` | 0 | fast mode; needs `um_shape_b=2`, `um_kb_user` and a host with `XNU_UM_INPROC=1` |
| `um_heapf` | 0 | fast mode: zone memory in one host file (3: all zones) |
| `um_cfile` | 0 | fast mode: the compressor's region in the same host file, a range of its own: one mapping per process instead of one per compressed segment page |
| `um_kb_keep` | 0 | native threads: a thread keeps its slot over user runs that are short on average (below `um_kb_keep_us`, 50) |
| `um_kb_host` | 0 | a native thread gives its CPU slot back for the length of a file call to the host |
| `um_kb_light` | 0 | with `um_kb_keep=1`: when the slot was not taken meanwhile, binding it again is skipped |
| `um_ip_lazy` | 1 | fast mode: other processes drop a removed kernel mapping later; 0: at once |
| `um_rw_barge_us` | 20 | fast mode: a reader goes past a writer that has waited this long for the page map lock; 0: never |
| `um_spin_yield` | 0 | fast mode: a wait for the page map lock or one of its small locks gives up its Linux CPU after 5 us |
| `um_lock_sleep` | 0 | fast mode (`FAST=1` sets 50): a wait for the page map lock sleeps in the host after this many us; the end of the lock wakes it |
| `um_enter_share` | 0 | fast mode (`FAST=1` sets 1): threads that go back to user code while another one sends the page map changes wait for that send, not for the lock |
| `um_lock_one` | 0 | `FAST=1` sets 1: only one writer at a time spins for a read/write lock; the others block at once |
| `um_pvlock` | 0, launcher 1 | a CPU that waits for a kernel lock sleeps; never with the fast mode |
| `um_sysrw` | 0, launcher 1 | allow the system call rewrite |
| `um_cow_priv` | 0, launcher 1 | see above |
| `um_shm` | 0 | shared and purgeable memory belongs to Linux; only with the in-process mode (`um_inproc=1`) |
| `um_hosted` | 0 | `FAST=1` sets 1: private anonymous memory belongs to Linux alone, from its creation on, and comes on top of `MEM`; only with the in-process mode (`um_inproc=1`) |
| `um_hosted_fork` | 0 | with `um_hosted=1`: fork lets Linux copy that memory on write |
| `um_fmap`, `um_fmap_fill` | 0, 16 | in-process mode, 1: a fault on signed file code also checks the pages around it that are in Linux's page cache already |
| `um_fs` | 0 | in-process mode: shared, writable mappings of unsigned files belong to Linux |
| `um_fs_ro` | 0 | the same for mappings that cannot be written |
| `um_fs_priv` | 0 | with `um_hosted=1`: the same for private mappings that can be written |
| `um_hand` | 0 | with `um_hosted=1`: a written private copy of a shared-region data page belongs to Linux |
| `um_native_anon` | 0 | some anonymous memory comes in whole ranges from one host file; in the in-process mode only with `um_native_demote=1` (default) |
| `um_ip_reuse` | 0 | in-process mode: finished host processes are cleaned, checked and used again |
| `um_pcislot` | 0 | the kernel's part of the PCI slot, see [pci-slot.md](pci-slot.md) |
| `um_iomfb` | 0 | UMIOMFB offers its display, see [iomfb.md](iomfb.md) |
| `um_framedone` | 0 | while a viewer looks at a display that WindowServer draws in software, its kdebug events for the steps of a frame enter the kernel. At the one that ends a drawn frame the host is told to look. Other programs map one filter page pair once. A trace session ends it. |
| `um_csr` | 0x7f, launcher 0x6f | System Integrity Protection flags |

"In-process mode" is the fast mode. The switches that give memory to Linux are explained in
[architecture.md](architecture.md#memory-that-linux-owns). Switches for logs are in [debugging.md](debugging.md).

Switches that only tests need exist in test builds only (`UM_TESTS=1` in the environment of the build). Such an image
says `TEST BUILD` at the start, and `xnu/build/check-product.sh` refuses it.

Some code is in the tree but off, and was never shown to help or to be complete: `um_shape_b` without the fast mode,
`um_user_release`, `um_uc_ahead`, `um_fault_around`.
