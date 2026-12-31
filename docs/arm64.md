# arm64

x86_64 is the platform that works. Two different things are called arm64 here, and neither runs macOS from this tree
today:

1. **An arm64 guest on an arm64 Linux host.** Parts exist, see below. The rest is in progress elsewhere and not merged.
2. **arm64 programs in an x86_64 guest**, by translation. See [translator/README.md](../translator/README.md). It is
   for test VMs only so far, and its kernel side is not merged.

## What is in the tree

| part | state (December 2026) |
|---|---|
| host program: loader, CPUs, interrupts, memory | builds with `make -C host ARCH=aarch64`; its tests pass under qemu (24-29 Dec) |
| kernel build | `UM_ARCH=arm64` compiles Apple's sources and links `xnu-um-arm64.kernel` |
| machine layer | the first pieces, `xnu/machine/um/arm64` |
| user processes | none. `host/user/skas/arm64/NOTES.md` has design notes. |
| display and network on the host | x86_64 only |
| fast mode | the arm64 files are present but not built |

## What differs from x86_64

- **Page size.** macOS on arm64 uses 16 KiB pages. Linux hosts with 4 or 16 KiB pages can work, hosts with 64 KiB
  cannot.
- **Kernel image.** Apple's linker accepts an arm64e kernel only as a static program that can be moved, not as a
  library.
- **Pointer signatures.** Apple's code signs pointers with keys in the CPU, and Linux gives each process its own. The
  loader has to sign the kernel's pointers with the keys of its own process or leave signing off (`--pac`).
- **Memory order.** x86_64 keeps the order of writes. On arm64 the slots shared with a user process need explicit
  release and acquire instructions.
