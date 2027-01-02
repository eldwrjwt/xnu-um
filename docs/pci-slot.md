# The PCI slot

One generic PCI slot lets a device program on the host show the guest a PCI function: register BARs that trap, one
memory BAR that is plain shared memory, and MSI. It is meant for a GPU device. Nothing in xnu-um knows any particular
device, and no device program is part of this tree: you name it. x86_64 only.

Everything is off by default. With none of the switches below nothing changes: no process, no thread, no interrupt
line, no change of the boot layout.

## Switches

| switch | where | effect |
|---|---|---|
| `PCI_SLOT=PROGRAM[,key=value,...]` | launcher | sets the next three for you: the option with your keys, `um_pcislot=1`, and in fast mode (`um_inproc=1`) `XNU_UM_INPROC_PCIMEM=1`. No default program. Refuses a missing file, arm64, and settings that do not go with it, each with one line |
| `--pci-slot dev=PATH[,...]` | host option | starts the device program `PATH` (absolute, no default) and offers its function in slot 0. Its other keys are listed at the head of `host/dev/pci/pcislot_module.c`; an unknown key is refused (slot stays empty). |
| `um_pcislot=1` | kernel boot-arg | the kernel takes the slot's windows and decodes the guest's accesses to them (`xnu/machine/um/x86_64/devices/um_pcislot.c`) |
| `XNU_UM_INPROC_PCIMEM=1` | host environment | fast mode only: offer the memory BAR (default 0: in fast mode the memory BAR is not offered, one line says so) |
| `um_pcitest=1` | kernel boot-arg, test builds only | allows `machdep.um.pcitest`, the helpers that map memory-BAR pages for a test program (`um_pcislot_sysctl.c`, `um_pcitest.cpp`; built only with `XNU_UM_TESTS=1`) |

On arm64 the host refuses `--pci-slot` and the kernel refuses `um_pcislot`, each with one line.

The guest side is **UMPCIBridge.kext** (`drivers/UMPCIBridge`, `build.sh`): a host bridge on Apple's IOPCIFamily that
publishes the slot's one function, its BARs at the kernel's fixed addresses and its MSI. Matching drivers then load
as on a real Mac.

With `PCI_SLOT` the launcher mounts the program's file alone, read-only, at `/pci-slot/NAME` in the container; the
rest of its folder is not added, so the program must not need libraries from there. The container has no GPU node. The
launcher does not load UMPCIBridge for you, except with `OS27=1 GUI=1`; name it in `KEXT_BUNDLES`, with
`KEXTS_ADD=com.apple.iokit.IOPCIFamily` for macOS 26.

Where `PCI_SLOT` has no `cache=` key, an overlay run gives the device the run root's own folder as `cache=`
([below](#a-cache-folder-and-a-driver-folder)): `slot-cache` beside the root's `upper/`, made with mode 0700 where
it is missing. It is kept host-side, like the root's machine identity: it is never in the guest's root or in a
layer, and no other run root uses it. `OVL_FRESH=1` moves it aside with the root. `PCI_CACHE=0` gives no folder. A
`RUNROOT=` boot gets none, and neither does a folder that is not yours with mode 0700; one line says so.

## The device program

- The program runs as a separate process in its own user, network, IPC and mount namespaces (no network), in a
  minimal read-only root: its executable, the library folders, the loader cache, the Vulkan ICD folder and
  `/dev/null`. If a mount or the switch of the root fails, it does not start. `gpu=1` adds the render node.
- It talks over one socketpair, with no path and no listening socket: either the slot's own small protocol or a
  subset of vfio-user (`proto=vfio-user`).
- It gets no guest RAM, unless you switch on `guestram=1` (below). Otherwise the only memory it shares is its own
  memfd for the memory BAR, which must be sealed
  `F_SEAL_SHRINK` and `F_SEAL_SEAL` and not write-sealed; otherwise the device is refused. With vfio-user, the
  doorbell fds it hands over must be real eventfds; otherwise the device is refused.
- Every register access has a time limit (`limit_ms`, 250 ms by default); past it the slot is dead. When the device
  ends, its memory BAR reads zeros, and no new mapping of it is made.
- When the slot dies while the guest runs (the device exits, is killed, closes its socket or breaks the protocol),
  the host raises the slot's interrupt once more. UMPCIBridge then finds the slot gone and terminates the device's
  PCI nub, so the guest driver is told as for a device pulled out, and a driver that ends its waits there (reims'
  does) ends them with an error instead of waiting for ever.
- The device program is trusted for availability, not for memory: see [known-issues.md](known-issues.md).

## A cache folder and a driver folder

Two keys of `--pci-slot`, both off by default, add one folder each to the device's root. Without them the root is
as described above.

- `cache=DIR`: the device's only writable folder, seen at `/cache`, read-write, with nosuid, nodev and noexec. It is
  meant for the device program's own cache, for example Mesa's shader cache. `DIR` must be yours, with mode 0700,
  on a mount that is not read-only.
- `drv=DIR`: one more folder, read-only, with nosuid and nodev, at its own path. It is meant for a driver the device
  loads, for example a Vulkan driver and its loader file. `DIR` must not be `/`, the root of a mount, or writable
  by group or others.

Both take a plain absolute path: no symbolic link anywhere on it, no `.` or `..` part, no `//`, and no slash at the
end. Anything else stops the device from starting. The host checks each folder once, on an open that follows no
link. The device's side opens it again the same way, takes it only if it is the same folder, binds it from that
open, and reads its flags back. Any difference stops the start.

Two weaknesses:

- The size limit is only the device program's own setting (Mesa's `MESA_SHADER_CACHE_MAX_SIZE`). A device program
  can fill the disk through `/cache`.
- The cache holds machine code that the device process loads later. A cache written during one boot carries that
  boot's influence into the next boot that uses it. Give each kind of VM a cache of its own, and never put one in an
  image or share it with another VM.

## WSL2's GPU

The key `wsl=1` of `--pci-slot`, off by default and only with `gpu=1`, adds WSL2's GPU path to the device's root, for
a device whose Vulkan driver runs on Direct3D 12 (Mesa's dzn). A user has run it on WSL2 with a hardware GPU
through dzn; we have not run it ourselves. Nothing detects WSL2: only the key turns it on.

WSL2 gives a Linux system the host's GPU through the device `/dev/dxg`, the libraries `libd3d12.so` and
`libdxcore.so` in `/usr/lib/wsl/lib`, and the host's driver package in `/usr/lib/wsl/drivers`, from which
Direct3D 12 loads the GPU maker's driver. Each of the two folders is a mount of its own there, which is why they are
not given through `drv=` (that key refuses a mount's root). With `wsl=1` the device also gets:

- `/dev/dxg`, bound as the render node is. If it is missing or not a character device, the device is not started,
  with one line.
- `/usr/lib/wsl/lib` and `/usr/lib/wsl/drivers`, read-only, with nosuid and nodev, at their own paths, as the library
  folders are. A missing one is left out and named in one line.
- `LD_LIBRARY_PATH=/usr/lib/wsl/lib` in its fixed environment.

A render node and `/dev/udmabuf` are taken when the host has them, as with `gpu=1` alone; neither is needed. Without
the key the root and the environment are as described above. With this key in `PCI_SLOT`, `run-macos.sh` gives the
guest's container `/dev/dxg` and `/usr/lib/wsl` (read-only), and refuses to start when the host has no `/dev/dxg`. The
host program in that container can then reach the GPU too, not only the device program.

## The device's screen

The key `pic=1` of `--pci-slot`, off by default and only with `proto=vfio-user`, gives the device a screen the host's
viewers show. The slot makes one memfd of fixed size (about 95 MiB of address space; pages only where the device
writes), seals it against growing and shrinking, and hands it to the device as its fd 5, with an eventfd as its
fd 6 (the device wakes the host) and another as its fd 7 (the host wakes the device). The layout is in
`include/um/picture.h`: a header, two cursor images and three frame buffers of at most 3840x2160, each page aligned.

- The source says what the display shows: the guest's scanout at an offset in the memory BAR (the host reads it
  there in place), a presented frame in the buffers, or nothing.
- The device writes a new frame into a buffer the host is not reading, then names it as the newest. The host takes
  the newest and reads only that one, so no viewer sees a half-written frame.
- After each frame and each change of the source the device adds 1 to the eventfd. The host then takes it at once,
  at most every 2 ms, instead of at its next vertical blank.
- The host sets a flag while a viewer is connected. Without one the device writes no frames. When the flag changes,
  the host adds 1 to fd 7, so a device need not look at it on a timer.
- The cursor is its own plane: an image of at most 64x64, its position, its hot spot and whether it shows.
- The host checks every value the device writes: the source (a scanout must lie wholly inside the memory BAR), buffer
  index, size, stride, format and the cursor's fields. A wrong value shows nothing; the next good one shows again.
- **Frames** (with `--display frames=1`, off by default, not yet tried in a desktop boot): the device names each
  complete frame in a small ring, a surface in the memory BAR or in the buffers, and the host reads it there in
  place. The host answers each frame in a second ring: when the viewer showed it (with no share viewer, when it
  became the picture), and when the surface is the device's again; the device answers a frame let go of with no
  SHOWN at once. The host then adds 1 to fd 7. Each entry is copied once and checked before anything of it is
  read; a wrong one is refused and answered as such.

`--display pic=1` shows this memory instead of the guest framebuffer ([display.md](display.md)). `run-macos.sh` adds
it when `PCI_SLOT` has `pic=1`. The memory stays mapped as long as the host runs, also after the device ends.

## Guest RAM for a GPU device (`guestram=1`)

`guestram=1` is a key of `--pci-slot` (and so of `PCI_SLOT`), off by default. It is taken only together with `gpu=1`
and `proto=vfio-user`; otherwise the slot stays empty, with one line. With it, a GPU device can draw into the guest's
own pages (an IOSurface's) in place, instead of into copies it keeps and writes back.

**What it means: the device program can read and write all of the guest's memory.** Every process's memory, the
kernel's data, disk and network buffers, keys and passwords in memory: all of it. Only switch it on for a device
program you trust as much as the kernel itself.

How it is given:

- Right after the vfio-user version exchange, the host sends the device one `DMA_MAP`: all of guest RAM, readable
  and writable, never executable, together with the guest RAM file itself. The device maps that file in its own
  process. A device that refuses the map is not started.
- The device holds the file, so it can reach all of it: the guest's RAM, the host-reserved device rings at the top
  of RAM, and the slide window the file also holds (the guest's slid shared-region pages). It cannot reach the
  host program's own memory, which is not in that file.
- The kernel image's read-only pages are not in the file: by default the host maps them from the image file and
  removes them from guest RAM, so the device neither reads nor changes them. With `XNU_UM_SHARE_KERNEL=0` they stay
  in guest RAM, and the device can change them too. The image's writable pages are always in it.
- The map is made when the device starts, before the kernel is loaded, so it cannot leave out more than that. It is
  never taken back; it ends with the device.
- The host seals the file against new seals before it hands it over, so the device cannot stop the guest's own
  mappings of its RAM that way.
- The host may still empty RAM pages the kernel has freed (free page reporting). A device that keeps using a page
  after the guest has released its surface reads zeros there, and what it writes lands in whatever the kernel uses
  the page for next.
- Nothing else about the device changes: the same root, namespaces, no network, limits. The slot still has no DMA
  path of its own: the device's DMA read and write requests are refused, as without the key.

In fast mode the pages a device uses in place must stay where they are: the guest driver wires them before it names
them to the device, and wired memory is the kernel's own (shared, host-owned and heap-file memory are taken back to
the kernel first, or never handed out that way). A page outside guest RAM is not in the map, and the device refuses
it; the guest driver then falls back to a copy for that surface.

## The memory BAR

The memory BAR (BAR2, at most 1 GiB) sits in a fixed window below RAM, the last window of the kernel's linear map. It is
mapped read-write and write-back and is never executable, in the kernel and in user programs, in every mode. Only the
device's one memfd is mapped there, and only within that window.

## GPU devices and their guest drivers

A GPU device program and the guest driver that goes with it are external bundles. No binary of them is part of this
tree; they are built and licensed on their own, and are named by the user at boot. reims-vgpu's ReimsGraphics is
one: its device program runs in the slot, and its kext is handed to the host's kext binder like ours
(`KEXT_BUNDLES`, `--kext-bundle`). [contrib/reims](../contrib/reims/README.md) holds our device program for it, our
patches to it and the build, and says how to boot macOS 26 with it.
