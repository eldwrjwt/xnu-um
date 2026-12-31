# Saved translations

Translated code of files can be kept and used again by the next process. Off unless root's folder `/private/var/db/xnu-um/a64sys` exists (by hand: `-A FOLDER`). If anything is wrong with a saved file, it is not used, and the
code is translated as always.

State: this works only in the test build (`TEST=1`) and is not ready for a product, see the last section.

## What is saved

- Only code that comes from a signed file: programs, libraries, dyld, the shared cache. Code that a program makes is never saved.
- One image for each code file; the shared cache has one for every 4 MiB of its addresses, opened when a block of it is first needed. An image has up to 8 files; when all places are taken they are joined into one.
- The name of a file is a hash over: the code hash of the arm64 file (for the cache: its header), slice, options that change code, the processor's features, and the build of a64run. Another build finds nothing.
- Saved code holds no addresses of a process. Guest addresses and jumps to other blocks go through a small private table.

## Who writes (the helper, `src/help.c`)

- A program leaves **hints** in `/private/var/db/xnu-um/a64-hints` when it ends, before exec, when a file's code is unmapped, and once 60 s after its second thread began: which file, and where blocks start. Nothing else.
- `a64run -F`, root, the **keeper**, takes the hints, opens the named file itself (owned by root, writable by nobody else) and starts a **worker** for each. The worker checks and maps the file as for a program, translates, and writes to
  one descriptor. It never runs any of it. The keeper reads the new file once more and gives it its name.
- A hint is data from anybody. A wrong start gives a right translation of bytes that nobody jumps to.
- The folder has a limit of 2 GiB; the longest unused files go first.

## What is checked before use

Name and build; owner, mode and type of folder and file; checksums (CRC32C) of header, directory, records and, for the copied form, of the code; every length and index against its range. The arm64 pages of a unit are read through the program's
own executable mapping, so XNU checks them, and their SHA-256 is compared with the saved one.

## Copied or mapped

- **Copied**: the code goes into the process's own region. It saves the translation but costs each process the memory. In a macOS 27 test VM with 2 GiB coreservicesd started after 40 to 51 s instead of 75 to 79 s, and then the guest ran out
  of memory and swapped.
- **Mapped**: all processes run the same read-only pages. Without `TEST=1` only from a sealed volume of UMHostFS, which this repository does not have yet; with it also from the ordinary folder, if root's empty file `map-test` is there.
  One test boot was made: no swap and half the memory of a boot without saved files, but a much slower start, and four units were refused as damaged. The damage came from the kernel, which rewrites a byte pattern in file pages. No boot has been
  made with a kernel that leaves these pages alone. Why the start was slower is open.

## Known weaknesses

1. Any process of root can write into the folder. A checksum finds damage, not an author.
2. A mapped file is not summed up again at use, and a mapped file that is cut short ends the program.
3. For the shared cache the keeper takes the result's name from the worker unchecked.
4. The first use of a unit holds the engine's lock.
5. A program that asks for its restartable ranges after its second thread has gone, within 60 s, is refused by XNU.
6. A hint whose time lies in the future is kept.
7. In a full macOS 27 boot one program (SubmitDiagInfo) once ended by an exception that was not seen without saved files. A wrong saved block is not ruled out.

## What a product still needs

1. **The program has to link.** The keeper gives up root for user and group 451 and first asks the directory service whether that number is free. The static program has none of the functions for this (`getpwuid_r`, `getgrgid_r`, `setgroups`,
   `setuid` and the like), so a static build without `TEST=1` stops at the link. `TEST=1` keeps root's number and does not need them.
2. **A number that is known to be free**, without a question at run time.
3. **Something that starts the keeper** and makes the two folders. There is no launchd file for it here.
4. **Memory:** a volume from which files can be mapped, or a decision that copying is enough.
5. A decision on each of the weaknesses above, and a full set of tests of the build without `TEST=1`.
