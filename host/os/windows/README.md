<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Windows host

**Experimental. It does not boot yet.** There is a host program without devices, without files from the host and without
any engine for user programs, so at most a test kernel can run in it (`tests/kernel-smoke`). Beside it are probes: small
programs that find out what Windows does in the places the host depends on. On Windows, use xnu-um in WSL2.

All code for Windows belongs into this folder. Nothing outside it knows about Windows.

## os.h on Windows

| file | what |
|---|---|
| `memory.c` | areas as placeholders, guest RAM as a section, files as views |
| `system.c` | plain files, the console, parking, time |
| `context.c` | faults as vectored exceptions, kicks as special user APCs |
| `errno.c` | Windows' error numbers as Darwin's; takes the place of `core/errno.c` |
| `arch.c`, `entry.S` | this CPU's pointer, the ways into the trampolines of `irq.S`, the host stacks; register dump |
| `crash.c` | faults go to the kernel or end the program with a report; takes the place of `core/crash.c` |
| `teb.h` | the words of a thread that assembler code and the kernel read through gs |
| `none.c` | says "not there" for what only Linux has |
| `test_mem.c` | `mem/mem.c` on Windows: guest RAM, and kernel memory in the kernel window |
| `test_window.c` | is the kernel window free at the start; if not, what lies there |
| `test_cost.c`, `test_calls.c` | what the kernel mappings of a boot cost, and the Windows calls behind them |
| `test_abi.c` | compiled only: does the compiler find a function with the wrong calling convention |
| `test_sys.h` | what `tests/test_os.c` needs of the system |

`build.sh OUT` compiles them and the shared part of the host in Git's bash on Windows, with the gcc of mingw-w64, and
runs the tests. Then it builds `tests/kernel-smoke` with LLVM and runs it with one CPU.
`.github/workflows/windows-host.yml` does the same on GitHub's machines.

**A kernel for this host must not use red zones** (`-mkernel` or `-mno-red-zone`): Windows runs what interrupts a thread
right below its rsp. Every stack that the host makes lies above the stacks that Windows makes (`os_area_take`).

**gs belongs to Windows**, which needs it at every moment. A kernel for this host is built with `-DUM_GS_IS_TAKEN` and
finds its CPU's data through a word of the thread (`include/um/thiscpu.h`).

**Link the host program with `-Wl,--disable-high-entropy-va`.** Otherwise Windows places stacks and heaps at random in
the low part of the address space, and at some starts one lies in the kernel window, which cannot move. The option
concerns this program alone.

When a part of a shown range is replaced, its rest is gone for a moment, and a thread that uses it then faults. Kernel
memory is therefore shown page by page (`os_ram_show_pages`). Time and Windows' own memory
are paid for each piece, not for each page (`probes/p_pages.c`).

## Probes

`probes/run.sh OUT` compiles and runs them in Git's bash on Windows, with clang. `.github/workflows/windows-probes.yml`
does the same on GitHub's machines. They report and judge nothing, use no network and change no setting.

| probe | question |
|---|---|
| `p_layout.c` | which addresses are free, and where Windows puts its own libraries |
| `p_segbase.c` | does Windows keep a gs or fs base that a program set, across switches, system calls and exceptions |
| `p_memory.c` | single 4 KiB pages of one section at chosen addresses, their cost, giving memory back |
| `p_fault.c` | cost of an exception handler, also on a foreign stack; redirecting a running thread; waking a thread |
| `p_frame.c` | a fault that goes on in a trampoline, the stack Windows uses, three ways to interrupt a thread |
| `p_pages.c` | what kernel memory shown page by page costs with `memory.c`, and how many pages its record holds |
| `p_whp.c` | is the Windows Hypervisor Platform there, and what do an exit, a system call inside, and a cancel cost |

## Limits that are known already

- **Guest RAM only grows.** Windows does not take single pages back from memory that is mapped at several addresses,
  which guest RAM must be. Until another way is found, memory that macOS has used once stays with the host program
  until it ends. On Linux it goes back.
- **All of guest RAM counts as promised memory** from the start, though pages take memory only when they are used. So
  RAM and page file together must have room for it.
- A wait has the grain of Windows' clock, not of nanoseconds.
- Interrupting a thread that computes in the kernel takes much longer than a signal on Linux.
