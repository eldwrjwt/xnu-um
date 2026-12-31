<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# User processes of the normal mode

SKAS means "separate kernel address space". Each macOS address space is one Linux process, called a stub. This folder
creates the stubs, changes their mappings and runs macOS threads in them. `um_skas.h` is the interface for the rest of
the host program; `x86_64/` has the only implementation.

## A stub

- It is forked from a small helper, the zygote, that has no guest memory mapped.
- Its own code and mailbox lie above 0x7fffffe02000, where macOS maps nothing.
- One thread (the mm thread) only carries out mapping work. Each macOS thread has its own Linux thread.
- Seccomp filters block every system call, except a few from exact instructions of our own code. They are needed for
  safety, not just as a second wall: Linux runs calls to the old vsyscall page without stopping the process.

## Mapping work

`as_batch` checks the whole list first, writes it into the mailbox and lets the mm thread do it. Several batches may be
queued. **No thread of a process reaches user code before the host has read the result of every batch queued for it.**
Keep this rule in every change.

If a mapping call fails in the stub, only that macOS process is killed. The usual cause is `vm.max_map_count`.

Page tables of idle stubs are given back after 10 seconds (`XNU_UM_SKAS_PTTRIM`), and mappings unused for 60 seconds
are removed (`XNU_UM_SKAS_PTEVICT`). They come back at the next page fault.

## Running threads

**Ring engine** (`run=ring`, set by the launcher). A thread that traps gets SIGSYS or SIGSEGV. Its handler writes the
registers into the thread's slot and wakes the virtual CPU with a futex. There are 124 slots per process; further
threads use ptrace.

**ptrace engine** (`run=ptrace`). The classic way, also the fallback when the CPU or Linux lacks FSGSBASE.

## What must be treated as hostile

The program can write to its slots, to the result page and to its signal frames. Therefore:

- copy a value once, check it, and use only the copy;
- check a thread number from the stub against the stub's own threads, and a file number against the file it should be;
- finish a mapping batch only on the signal that the mm thread alone can send;
- on a broken frame kill that process, never the guest.

**Known hole:** the state "stopped" in a slot is also written by the program. See
[docs/known-issues.md](../../../docs/known-issues.md#normal-mode).

A killed stub may still run for a moment on another CPU. `x86_64/stubgone.h` waits until all its threads are gone
before its pages are used again.

## Tests

`make -C tests/skas check` (in a container; needs `SYS_PTRACE` and no seccomp profile). `make -C tests/skas fstop`
shows the known hole and is not part of `check`. `XNU_UM_SKAS_CHECK=N` compares the real mappings with the wanted ones
while a guest runs.
