<div align="center">

<h1>xnu-um</h1>

<p><strong>Run Apple's real XNU kernel and unmodified macOS as ordinary Linux processes.</strong></p>

<p>
  <a href="https://github.com/eldwrjwt/xnu-um/actions/workflows/unit.yml"><img alt="Unit tests" src="https://github.com/eldwrjwt/xnu-um/actions/workflows/unit.yml/badge.svg?branch=main" /></a>
  <img alt="XNU 12377.121.6" src="https://img.shields.io/badge/XNU-12377.121.6-111827?style=flat-square" />
  <img alt="macOS 26" src="https://img.shields.io/badge/macOS-26%20(x86__64)-6b7280?style=flat-square&logo=macos" />
  <img alt="Host Linux x86_64" src="https://img.shields.io/badge/Host-Linux%20x86__64-2563eb?style=flat-square&logo=linux&logoColor=white" />
  <img alt="KVM not required" src="https://img.shields.io/badge/KVM-not%20required-16a34a?style=flat-square" />
  <img alt="License BSD-2-Clause-Patent" src="https://img.shields.io/badge/License-BSD--2--Clause--Patent-059669?style=flat-square" />
</p>

<p>
  <a href="#quick-start">Quick start</a> |
  <a href="#how-it-works">How it works</a> |
  <a href="#status">Status</a> |
  <a href="#documentation">Documentation</a>
</p>

</div>

---

## What is xnu-um?

**xnu-um** is to macOS what User-Mode Linux is to Linux. It builds Apple's open-source XNU kernel as a normal Linux user
process and boots an unmodified macOS 26 on it: `launchd`, the shell, the window server, the Dock, Finder and
applications.

There is no virtual machine: no KVM, no kernel module, no root rights. macOS programs run directly on the CPU inside
Linux processes, and the real XNU handles their system calls, Mach messages, memory and files.

## Highlights

- **The real kernel.** Mach IPC, VM, BSD, VFS and IOKit come from Apple's published source, `xnu-12377.121.6`, not from
  a reimplementation.
- **Unmodified macOS.** Apple's own `launchd`, `dyld`, shared cache, daemons and applications, exactly as Apple ships
  them.
- **Apple's own security extensions.** AMFI, Sandbox and other kernel extensions are linked from Apple's kernel
  collection.
- **A full desktop.** Automatic login, Dock, Finder, Terminal, Safari, TextEdit; seen over VNC or as PNG files.
- **Files stay on Linux.** The macOS root is a plain folder. Guests share one read-only copy, and Linux's page cache,
  and each has its own writable layer.
- **Devices.** Display, keyboard and mouse, clipboard, network through a user-mode NAT (off by default), SMC.
- **One small interface.** Kernel and host meet in a single table of functions, described in
  [docs/interface.md](docs/interface.md).

## How it works

> XNU decides what is allowed. Linux does the work.

```mermaid
flowchart TB
    A["macOS 26 programs<br/>launchd, WindowServer, Finder, Safari"]
    B["XNU kernel image<br/>Apple's XNU + our machine layer + our drivers + Apple's kexts"]
    C["Host program xnu-um<br/>loader, CPUs, memory, devices"]
    D["Linux<br/>threads, mmap, page cache, files"]
    A -->|"system calls, page faults"| B
    B -->|"struct um_hostops"| C
    C --> D
    A -.->|"runs directly on the CPU"| D
```

A *machine layer* takes the place of XNU's hardware code: page tables become `mmap` calls, CPUs become threads,
interrupts become signals and wake-ups. [docs/architecture.md](docs/architecture.md) follows a system call, a page fault
and an interrupt through all parts.

## Status

With macOS 26.6.2 (25G83):

| | |
|---|---|
| ✅ | Text boot to a root shell with `launchd` and Apple's daemons |
| ✅ | Desktop with automatic login, Dock, Finder and applications |
| ✅ | Display over VNC, keyboard, mouse, clipboard, screen resize |
| ✅ | Outgoing network through NAT, no incoming connections |
| 🚧 | **Fast mode:** programs and kernel in one address space. Boots to a shell and runs programs; [`FAST=1`](#fast-mode), off by default, isolation is weak |
| 🚧 | **Memory owned by Linux:** in fast mode Linux keeps the programs' private memory itself, and with more [switches](docs/architecture.md#memory-that-linux-owns), off by default, also shared memory and file mappings |
| 🚧 | **arm64 programs** on an x86_64 host through a [translator](translator/README.md). In the tree, for test guests only |
| 🚧 | **macOS 27** on an x86_64 host, for test guests, off by default ([`OS27=1`](docs/macos27.md)). In the fast mode its arm64 programs run through the translator, and the desktop comes up complete: login, menu bar, Dock, Finder, mouse and keyboard. It is drawn in software: WindowServer's Metal device is [ReimsGraphics](contrib/reims/README.md) on a software Vulkan driver. You bring the root and Apple's part of the layers (no script makes them yet) and a build of `contrib/reims`. Not working: the disk's icon, the search index, extensions |
| 🚧 | **PCI slot:** a device program that you name can show the guest [one PCI device](docs/pci-slot.md). Off by default, x86_64 only. [contrib/reims](contrib/reims/README.md) has one, `reims-shell`: you build it yourself, and it runs as a separate process |
| 🚧 | **GPU and Metal:** by default macOS draws in software, and programs that need Metal fail. With the PCI slot and [contrib/reims](contrib/reims/README.md) the guest has a Metal device; experimental, off by default |
| ❌ | Audio, camera, Bluetooth, USB, sleep; iMessage, FaceTime and phone features |

Known bugs and weak points: [docs/known-issues.md](docs/known-issues.md).

What costs time, and how to measure it: [docs/performance.md](docs/performance.md).

## Quick start

You need:

- an x86_64 Linux host with Docker, Linux 5.9 or later;
- 2 to 3 GiB of free memory for a text guest, about 4.5 GiB for a desktop;
- 55 to 130 GB of free disk to make the macOS root, 27 GB to keep it, and about 10 GB for the build tools;
- a checkout of the UniXNU project, whose script builds the Apple-target tools, and Apple's public XNU source;
- the right to use macOS. It is **not** included: a script downloads Apple's public installer and unpacks it on your
  machine.

[QUICKSTART.md](QUICKSTART.md) has every step, from the container images to the desktop. When all is built, a boot is
one line:

```bash
# A root shell in macOS
tools/bootslot.sh env RUN=shell1 SHELL=1 MEM=1G tools/run-macos.sh

# One command, then shut down
tools/bootslot.sh env RUN=job1 CMD='sw_vers; uname -a' tools/run-macos.sh

# The desktop, visible over VNC on a private unix socket (needs your own SMC key file)
tools/bootslot.sh env RUN=desk1 GUI=1 OSK=1 AUTOLOGIN=1 SHELL=1 VIEW=1 tools/run-macos.sh
```

## Fast mode

`FAST=1` starts a guest in the fast mode: macOS programs, the kernel and the host program share one address space, so a
system call needs no switch between two threads. The same build and the same macOS root serve both modes.

```bash
tools/bootslot.sh env FAST=1 RUN=shell1 SHELL=1 MEM=2G tools/run-macos.sh
```

It is experimental and off by default. **Its isolation is weak:** a program in the guest can read the memory of the
kernel and of the host program, and one made for it can write there. Run only programs you trust. It needs an x86_64
host. Text guests are tested; the macOS 26 desktop
starts and logs in, but has had few runs. How it works and what the switch sets: [docs/architecture.md](docs/architecture.md#fast-mode-experimental).

## Project structure

```text
include/um/   the interface between kernel and host, and the device protocols
xnu/          the kernel: build scripts, patches to Apple's source, our machine layer (xnu/machine/um)
host/         the Linux program xnu-um: loader, CPUs, memory, user processes, devices
drivers/      our kernel drivers: file system, display and input, network, SMC, PCI bridge, platform
translator/   a64run, runs arm64 macOS programs on the x86_64 kernel
tools/        launcher, container wrappers, builder of the macOS root, measuring tools
tests/        tests of the loader, processes, file system, network, display and userland
docker/       recipe of the development image
docs/         the documents below
```

## Tests

`tools/ci/unit.sh` runs the unit tests that need only a plain Linux host, without macOS files and without a guest. GitHub
runs the same script on x86_64 and arm64 for every change. `tools/ci/kernel.sh` builds the x86_64 kernel and boots it with
our own test programs, also without macOS files. Which test covers what: [AGENTS.md](AGENTS.md#test).

## Documentation

| | |
|---|---|
| [Architecture](docs/architecture.md) | the parts, and how they work together |
| [Interface](docs/interface.md) | the kernel/host interface, function by function |
| [Kernel changes](docs/kernel-changes.md) | what we change in Apple's code, and why |
| [Drivers](docs/drivers.md), [HostFS](docs/hostfs.md), [Display](docs/display.md) | devices and files |
| [PCI slot](docs/pci-slot.md), [UMIOMFB](docs/iomfb.md) | an external device program; the display of macOS 27 |
| [macOS root](docs/macos-root.md) | how the macOS folder is made |
| [Performance](docs/performance.md), [Debugging](docs/debugging.md) | measuring and finding faults |
| [arm64](docs/arm64.md), [Translator](translator/README.md), [macOS 27](docs/macos27.md) | arm64 hosts and arm64 programs |
| [Known issues](docs/known-issues.md) | what is broken or weak |
| [AGENTS.md](AGENTS.md) | rules for everyone who changes the code |

## Security

> [!WARNING]
> **Do not run programs you do not trust.** Isolation between guest and host has had no independent review, and a known
> hole lets a crafted program read the memory of another guest process. Fast mode has only weak isolation: a program can
> read kernel and host memory, and without protection keys in the CPU it can also write it.

## Licence

Our own code is [BSD-2-Clause-Patent](LICENSE); each file has an SPDX line. XNU and the Apple headers in `third_party/`
folders are under Apple's APSL 2.0, with their origin in the `SOURCES.md` files. The header of OSPrism's display protocol
in `host/dev/display/third_party/uhp` is under Apache-2.0. This repository contains no Apple
binary, no Apple key and no macOS file.

This is a research project and has no connection with Apple. macOS, Finder and Safari are trademarks of Apple Inc.
