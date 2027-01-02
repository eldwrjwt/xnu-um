# arm64

x86_64 is the platform that works. Two different things are called arm64 here, and neither runs macOS from this tree
today:

1. **An arm64 guest on an arm64 Linux host.** Parts exist, see below. The rest is not in this tree.
2. **arm64 programs in an x86_64 guest**, by translation. See [translator/README.md](../translator/README.md), and
   [macos27.md](macos27.md) for the kernel's part. Both are for test guests only and off by default.

## What is in the tree

| part | state |
|---|---|
| host program: loader, CPUs, interrupts, memory | builds on arm64 with `make -C host`, or elsewhere with `ARCH=aarch64`; its tests pass |
| kernel build | `UM_ARCH=arm64` compiles Apple's sources and links `xnu-um-arm64.kernel` |
| machine layer | the first pieces, `xnu/machine/um/arm64` |
| user processes, normal mode | none. `host/user/skas/arm64/NOTES.md` has design notes. |
| user processes, fast mode: the host's half | `make -C host fast` builds it; its tests pass (`make -C host a64-tests`). No kernel in this tree uses it yet. |
| network on the host | x86_64 only |
| display on the host | part of the fast-mode host, not tried with a guest |

## User processes in fast mode

Each address space is a Linux process that also has the kernel and the host program mapped, as on x86_64
(`host/user/skas/arm64/skas_arm64.c`). **Nothing keeps a program away from the kernel's memory**: x86_64 has protection
keys against accidents, here there is no such thing. Trusted programs only.

- **System calls.** A seccomp filter turns each `svc` of the program into a signal with all registers. Linux changes x0
  for a few values on that way; the filter passes on what is lost (`a64inproc.c`).
- **Thread register.** macOS programs read `tpidrro_el0`, which Linux keeps at 0. After XNU has checked a page, the
  kernel hands the host a copy in which these reads name `tpidr_el0`. Executable mappings show the copy, all others the
  original (`text_copy`, `a64text.c`). The host accepts no other change. The files on disk stay as they are.
- **Shared library cache.** For the cache, a list says where these instructions are. `XNU_UM_TEXT_SITES=DIR` names the
  folder with the lists. Without a list the kernel gets "no list" and decides itself.
- **Return from a kernel fault** is a `brk`, not a signal the thread raises: guest processes block that signal.
- **Kernel threads** stay on virtual CPUs, as on x86_64: only the first process can make host threads.
- **Limit of mappings.** When a process has used up Linux's limit of mappings, the host ends the machine with a message.
  On x86_64 it gives mappings back first.

## What differs from x86_64

- **Page size.** macOS on arm64 uses 16 KiB pages. Linux hosts with 4 or 16 KiB pages can work, hosts with 64 KiB
  cannot.
- **Kernel image.** Apple's linker accepts an arm64e kernel only as a static program that can be moved, not as a
  library.
- **Pointer signatures.** Apple's code signs pointers with keys in the CPU, and Linux gives each process its own. The
  loader has to sign the kernel's pointers with the keys of its own process or leave signing off (`--pac`).
- **Memory order.** x86_64 keeps the order of writes. On arm64 the slots shared with a user process need explicit
  release and acquire instructions.
