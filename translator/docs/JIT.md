# Programs that make their own arm64 code

Off by default; `-G` turns it on, only for a program started by hand. Without it such a request stops the program by name.

## What is allowed

- Only memory that XNU granted as MAP_JIT, only in programs that are neither hardened nor entitled, not shared with another process, and not mapped a second time in the same one.
- All requests go to XNU as asked. Where our x86_64 process may do more than an arm64 one, a64run gives the arm64 answer: writable and executable memory without MAP_JIT is refused.
- A range is entered as code only after the kernel's yes, with the rights that it really gave. A forked child asks again for each range.
- Never saved, see `AOT.md`.

## Changed code

- CTR_EL0 says that both cache calls are needed, with lines of 64 bytes. IC IVAU drops all translations that touch the 4 KiB page of the line, and every direct jump into them, before it returns; so it is complete at the program's DSB.
- A block that was being translated at that moment is thrown away. A thread inside an old block leaves at its end, as on hardware before its ISB.
- The memory of dropped blocks is not used again until the whole code region is emptied: all threads leave it, it is cleared once, they go on. A thread that the program suspended inside a block holds this up; after 15 s a64run stops by name.

## Differences from an Apple chip

- The switch between writing and running (pthread_jit_write_protect_np) is reported as not there. MAP_JIT memory is then writable and executable at once. A program that relies on the fault does not get one.
- Memory made executable later without MAP_JIT stops by name.

## Open

- The same memory at two addresses: a flush through one would have to drop the code of the other. It stops by name today.
- Patching code is dear: one lock and one call for each 64 bytes.

Tests: part `jit` of `tests/run.sh`.
