# Host folders as file systems

macOS sees no disk. Its root is a folder on the host, called an export. The kernel driver UMHostFS (`drivers/UMHostFS`)
turns file operations into calls to the host module `host/dev/hostfs`, which works as an ordinary user.

There is one file cache, that of Linux. `read` and `write` go straight to the host, and mapped files come from the
file window (see [architecture.md](architecture.md#memory)).

## How macOS data is stored

| macOS object | on the host |
|---|---|
| file, folder, symbolic link, hard link | the same |
| device, fifo, socket | an empty file; the real type is in the metadata |

Linux cannot store everything that macOS knows about a file, so extended attributes hold the rest:

| attribute | content |
|---|---|
| `user.xnu-um.meta` | one text line, for example `v1 mode=0104755 uid=0 gid=0 flags=0x88000 btime=1234567000000000` |
| `user.xnu-um.x.NAME` | a macOS attribute of up to 1024 bytes |
| `user.xnu-um.r.NAME` | the number of a file in `.xnu-um/xattr/` that holds a larger one |
| `user.xnu-um.rw` | this folder or file may be written in a sealed export |

- A file without `meta` belongs to root and has the host's permission bits. Setuid bits never reach the host file.
- The guest cannot see `.xnu-um` or the attributes themselves.
- `tools/hostfs-import` writes the same layout. Files that macOS keeps compressed are unpacked at import.

## Safety

- Each lookup is one name in one folder, opened without following links. `..` stops at the root of the export. Another
  file system mounted below is refused.
- A **sealed** export is read-only except below a `user.xnu-um.rw` mark. The launcher uses it (`SEALED=1`), and
  `mklayout.py` sets the marks on the folders that macOS has on its data volume. Every refusal is EROFS.
- Do not change an export on the host while a guest uses it.

## The exports of a guest

| number | mounted at |
|---|---|
| 0 | `/` and `/System/Volumes/Preboot`; chosen by the boot argument `rd=hostfs` |
| 1 | `/System/Volumes/Data`; the same tree as 0 |
| 2 | the folder with the local user accounts |

Exports with the same root and the same options share their files: a file has one identity, whichever way a program
reaches it.

macOS has a system volume and a data volume joined by "firmlinks". Here both are one tree.

An export may ignore upper and lower case, as macOS disks do. Letters with accents must be written the same way (no
Unicode normalization).

## When data reaches the disk

| the program calls | the host does | time for 4 KiB (December 2026, XFS on a network disk) |
|---|---|---|
| `fsync` | starts writing, does not wait | 147-150 us |
| `fcntl(F_BARRIERFSYNC)` | `fdatasync` | 885-903 us |
| `fcntl(F_FULLFSYNC)` | `fsync` | 996-1045 us |

Written data is in Linux's cache at once and survives a crash of the guest. If the host loses power, data that was only
`fsync`ed can be lost. On a Mac, `fsync` waits for the drive. The host program waits as well with
`XNU_UM_HOSTFS_FSYNC_DATA=wait`, or does a complete `fsync` with `=full`. The launcher does not pass this variable on
yet.

## File descriptors

Each file that XNU keeps in memory holds one descriptor on the host, a listed folder one or two. The number of such
files is limited to guest memory / 64 KiB + 1024, at most 24576. One costs about 1.1 KiB of Linux kernel memory. A part
of the limit is kept back for the rest of the host program; beyond it the guest gets ENFILE. The launcher sets the limit
to 262144.

## Settings for debugging

How to set them: [debugging.md](debugging.md#settings-of-the-host-program).

| variable | effect |
|---|---|
| `XNU_UM_HOSTFS_OPSTATS=N` | print counts and times of all operations every N seconds |
| `XNU_UM_HOSTFS_TRACE_ERR=1` | log each failing operation |
| `XNU_UM_HOSTFS_TRACE_SEALED=1` | log each write that the seal refused |
| `XNU_UM_HOSTFS_TRACE_LOOKUP=FILE` | log each lookup to a file |

Tests: `make -C tests/hostfs`.

## Limits

- A write through a mapping can be lost when another program uses `write` on the same page at the same moment.
- Pages that a program locked in memory are not updated by a `write` of another program.
- Symbolic links have no owner, mode or attributes of their own.
- A listing shows devices as ordinary files; `stat` shows the real type.
- A file can be found by its number only while XNU has it in memory.
- A file with two hard links, one inside and one outside a writable folder, can be changed through the writable name.
- A program that needs its own copy of the shared library region, for example after `chroot`, does not start ("Library
  missing", found by reading on 30 Dec 2026 after a failed boot). The kernel then finds the library cache through
  another mount than it expects.
