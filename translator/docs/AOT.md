# Saved translations

Translated code of files can be kept and used again by the next process. Off unless root's folder `/private/var/db/xnu-um/a64sys` exists (by hand: `-A FOLDER`). Whatever is wrong with a saved file: it is not used, and the
code is translated as always.

## What is saved

- Only code that comes from a signed file: programs, libraries, dyld, the shared cache. Code that a program makes is never saved.
- One image for each code file; the shared cache has one for every 4 MiB of its addresses, opened when a block of it is first needed. An image has up to 8 files; when all places are taken they are joined into one.
- The name of a file is a hash over: the code hash of the arm64 file (for the cache: its header), slice, options that change code, the processor's features, and the build of a64run. Another build finds nothing.
- Saved code holds no addresses of a process. Guest addresses and jumps to other blocks go through a small private table.

## Who writes (the helper, `src/help.c`)

- A program leaves **hints** in `a64-hints` when it ends, before exec, when a file's code is unmapped, and once 60 s after its second thread began: which file, and where blocks start. Nothing else.
- `a64run -F`, root, the **keeper**, takes the hints, opens the named file itself (owned by root, writable by nobody else) and starts a **worker** for each. The worker checks and maps the file as for a program, translates, and writes to
  one descriptor. It never runs any of it. The keeper reads the new file once more and gives it its name.
- A hint is data from anybody. A wrong start gives a right translation of bytes that nobody jumps to.
- The folder has a limit of 2 GiB; the longest unused files go first.

## What is checked before use

Name and build; owner, mode and type of folder and file; checksums (CRC32C) of header, directory, records and, for the copied form, of the code; every length and index against its range. The arm64 pages of a unit are read through the program's
own executable mapping, so XNU checks them, and their SHA-256 is compared with the saved one.

## Copied or mapped

- **Copied** (what there is without `TEST=1`): the code goes into the process's own region. It saves the translation but costs each process the memory. In a macOS 27 test VM with 2 GiB coreservicesd started after 40 to 51 s instead of 75 to 79 s, and then
  the guest ran out of memory and swapped.
- **Mapped** (`TEST=1`, with root's empty file `map-test` in the folder): all processes run the same read-only pages. No swap and half the memory of a cold boot, but in the one boot that was made the start was much slower, and four units were refused as damaged.
  The damage came from the kernel, which rewrote a byte pattern in file pages; a repaired kernel has not been booted with it yet. Why it was slower is open.

## Known weaknesses, to be decided before this is on by default

1. Any process of root can write into the folder. A checksum finds damage, not an author.
2. A mapped file is not summed up again at use, and a mapped file that is cut short ends the program.
3. The worker gives up root for a number of its own (451) and asks the directory service whether that number is free. The static program can not ask, so the helper stops. `TEST=1` keeps root's number instead. This has to be solved for a product.
4. The first use of a unit holds the engine's lock.
5. A program that asks for its restartable ranges after its second thread has gone, within 60 s, is refused by XNU.
6. A hint whose time lies in the future is kept.
7. In a full macOS 27 boot one program (SubmitDiagInfo) once ended by an exception that was not seen without saved files. A wrong saved block is not ruled out.

(Comments in the source name sections of the longer working paper that this text replaces; section 10 there is "Who writes" here.)
