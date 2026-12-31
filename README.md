# xnu-um

xnu-um runs macOS programs on Linux without a virtual machine. It builds Apple's open-source XNU kernel as an ordinary
Linux user process and starts an unmodified macOS 26 (x86_64) userland on it: launchd, the shell, the window server,
Finder and applications. It runs as an ordinary user in a container; no kernel module and no hardware virtualization are
needed.

The idea is the one of User-Mode Linux, applied to XNU. The kernel is a real Mach-O kernel image. A small Linux program
loads it and gives it CPUs (threads), memory (a memory file) and devices. macOS programs run directly on the CPU, inside
Linux processes that the kernel controls.

**Do not run programs you do not trust.** Isolation between the guest and the host is a goal of the normal mode, but it
has had no independent security review. The experimental fast mode has only weak isolation: a program running in it can
read kernel and host memory, and without protection keys in the CPU it can also write it.

## What works (measured in December 2026, macOS 26.6.2, build 25G83)

- Boot to a root shell, with Apple's own launchd, dyld, shared cache and daemons.
- Boot to the login window and to the desktop with Dock and Finder. macOS draws in software.
- Terminal, Safari, Calculator and similar applications start and run.
- Apple's own kernel extensions for code signing (AMFI), Sandbox and others, linked from Apple's kernel collection.
- Files: the macOS root is a normal folder on the Linux host, shared read-only between guests, with a private writable
  layer for each guest.
- Outgoing network through a user-mode NAT, off by default. No incoming connections.
- Screen as PNG files or over VNC on a private unix socket; keyboard and mouse; shared clipboard; screen resize.

## What does not work

- No GPU: there is no Metal device in the guest. Programs that need Metal fail or fall back to software.
- No audio, camera, Bluetooth, USB or sleep.
- No iMessage, FaceTime or phone features in the default setup; their services are turned off.
- arm64 macOS programs do not run in a normal x86_64 guest yet; see below.
- Known bugs and weak points: [docs/known-issues.md](docs/known-issues.md).

In progress:

- A translator for arm64 programs ([translator/](translator/README.md)). It is in the tree, for test VMs only so far;
  the kernel side is not merged.
- The fast mode. Its base is in the tree, off by default; other parts are still to be merged.
- macOS 27. It is not in this tree yet.

## What you need

- A Linux x86_64 host with Docker and Linux 5.9 or later (user FSGSBASE). A text guest is capped at 2 to 3 GiB of
  memory, a desktop guest at 4.5 GiB with the default settings.
- The UniXNU project's checkout and toolchain image. They supply the XNU source and the Apple-target build tools.
- macOS itself is not included. A script downloads Apple's public installer from Apple and unpacks it on your machine.
  You are responsible for having the right to use it.

Start with [QUICKSTART.md](QUICKSTART.md).

## Folders

| folder | content |
|---|---|
| `include/um/` | the interface between the kernel image and the Linux host program; device protocols |
| `xnu/` | the kernel: build scripts, configuration, patches to Apple's source, and our machine layer (`xnu/machine/um`) |
| `host/` | the Linux program `xnu-um`: loader, CPUs, memory, user processes, devices |
| `drivers/` | our kernel drivers: file system, display and input, network, SMC, platform |
| `translator/` | a64run: runs arm64 macOS programs on the x86_64 kernel, for test VMs only so far |
| `tools/` | launcher, container wrappers, builder of the macOS root (`macos-root/`), measuring tools (`bench/`) |
| `tests/` | tests of the kernel loader, user processes, file system, network, display and userland |
| `docker/` | recipe of the development image |
| `docs/` | the documents below |

## Documents

- [docs/architecture.md](docs/architecture.md): the parts, and how a system call, a page fault and an interrupt travel
- [docs/interface.md](docs/interface.md): the kernel/host interface, function by function
- [docs/kernel-changes.md](docs/kernel-changes.md): what we change in Apple's code, and why
- [docs/drivers.md](docs/drivers.md), [docs/hostfs.md](docs/hostfs.md), [docs/display.md](docs/display.md)
- [docs/macos-root.md](docs/macos-root.md): how the macOS root is made
- [docs/performance.md](docs/performance.md), [docs/debugging.md](docs/debugging.md), [docs/arm64.md](docs/arm64.md)
- [docs/OVERVIEW.zh.md](docs/OVERVIEW.zh.md): overview in Chinese
- [AGENTS.md](AGENTS.md): rules for everyone who changes the code

## Licences

Our own code is BSD-2-Clause-Patent (SPDX line in each file). XNU and the Apple headers in `third_party/` folders are
under Apple's APSL 2.0; their origin is recorded in the `SOURCES.md` files. No Apple binary, no Apple key and no macOS
file is part of this repository.
