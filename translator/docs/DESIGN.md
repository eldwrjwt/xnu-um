# How a64run works

## Start

Two ways:

- **By the kernel.** With the kernel's switch for it (default off; not in this repository yet), exec of an arm64 program loads a64run into the process of that program: identity, rights and signing flags are the program's own. The kernel hands over a page with
  facts (signing, sandbox, machine, region for code). a64run then takes no options at all; all words belong to the program. If a fact is missing or unclear, it stops with a message. There is no second way.
- **By hand**, `a64run [options] program ...`, for tests. Then a64run is the process. It refuses what the kernel can not judge for it: set-id programs, entitlements, launch constraints, sandboxed callers, files marked as downloaded.

The program's own arm64 dyld does the linking, from the unmodified files. a64run does not know the format of the shared cache; it only offers dyld a second shared region for arm64.

## Code

- Code is translated only from memory that XNU mapped as executable, and each page is read once through that mapping first, so XNU's page check decides. A file whose signature was not accepted is not translated.
  Refusing code without any hash is a64run's work. Refusing a wrong hash is XNU's; that was read in its source, not tested.
- Translated code goes into one region (128 MiB). When it is full, all threads leave it, it is emptied once, and they go on. It is never freed or refilled while a thread can still be inside.
- A block is found by its guest address. Direct jumps are linked; when code changes, the links lead back to the dispatcher.
- Pointer signing is off by default: signing and checking leave the pointer as it is. `-K` does it fully. Signatures then differ from Apple's, whose cipher is not public.
- An instruction that is not known stops the program with its address and code.

## Memory

- The program sees pages of 16 KiB, the kernel has 4 KiB. Requests are rounded and checked for 16 KiB. When a program frees a block whose rest was never mapped, that rest is left out of the request, and nothing else is.
- Both writable and executable memory is passed on to the kernel, and its answer is given to the program. If the kernel grants it, a64run stops by name instead of translating from it. The one exception is MAP_JIT, see `JIT.md`.

## Threads, signals, processes

- Each thread of the program is a native thread with the same Mach port. a64run has no thread of its own before the program has a second one, because XNU has calls that only a program with one thread may use.
- A signal is noted, and delivered between two blocks with exact registers and an arm64 frame. A fault inside a block gives exact registers too.
- A system call that a signal kept from starting is made afterwards, once.
- fork: all locks of a64run are taken before it, and new in the child. exec and spawn go to the kernel.
- Sandbox: only the arm64 libSystem enters the app sandbox, at its usual place. If the kernel says that a program must be sandboxed, no code of the program itself runs before that entry has succeeded (`static/as/entry.c`).

## The static form

A normal program would bring the native dyld and libSystem into the process: a second runtime, a second entry into the sandbox, and memory. So a64run is static. `static/thr` has threads, locks and thread-local memory on
XNU's own calls; `static/as` has the memory allocator, the small part of the C and C++ library that is used, and the kernel calls. Nothing below 4 GiB is mapped, as in an arm64 process.
A thread-local variable must start with zeros; `static/check/emutls.py` checks the linked file for it.

## Differences from an arm64 Mac

| what | difference |
|---|---|
| FPSR | some exception flags (invalid, inexact, overflow, underflow, divide) are not as on hardware. OPEN: a program that tests them after a computation can get a wrong answer |
| results of floating point and SIMD | compared with a Neoverse V1: equal in all forms that were known then |
| stxr | succeeds when another thread stored the same value in between |
| failed pointer check with `-K` | gives an address that faults when used; newer chips fault at the check |
| SVE, memory tagging, BFloat16, I8MM | not there |
| signals | one of each kind is kept while a thread is on its way out of a block |
| last page of a file, mapped with MAP_FIXED | the 4 KiB pages after the end of the file fault instead of reading zero |
| MAP_FIXED over a block that is mapped only in part | not repaired yet |
| timing | instructions whose time must not depend on data have no such promise here |

## Rules that stay

- No Apple file is changed, copied into an image or signed again. No signing, sandbox or enforcement rule is switched off. A refusal by the kernel is final and is reported with file, call and error.
- No lists of programs and no guessing by name.
