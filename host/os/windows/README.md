<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Windows host

**Experimental. It does not boot yet.** There is no Windows host program, only probes: small programs that find out what
Windows does in the places a host program would depend on. On Windows, use xnu-um in WSL2.

All code for Windows belongs into this folder. Nothing outside it knows about Windows.

## Probes

`probes/run.sh OUT` compiles and runs them in Git's bash on Windows, with clang. `.github/workflows/windows-probes.yml`
does the same on GitHub's machines. They report and judge nothing, use no network and change no setting.

| probe | question |
|---|---|
| `p_layout.c` | which addresses are free, and where Windows puts its own libraries |
| `p_segbase.c` | does Windows keep a gs or fs base that a program set, across switches, system calls and exceptions |
| `p_memory.c` | single 4 KiB pages of one section at chosen addresses, their cost, giving memory back |
| `p_fault.c` | cost of an exception handler, also on a foreign stack; redirecting a running thread; waking a thread |
| `p_whp.c` | is the Windows Hypervisor Platform there, and what do an exit, a system call inside, and a cancel cost |

## Limits that are known already

- **Guest RAM only grows.** Windows does not take single pages back from memory that is mapped at several addresses,
  which guest RAM must be. Until another way is found, memory that macOS has used once stays with the host program
  until it ends. On Linux it goes back.
- Interrupting a thread that computes in the kernel takes much longer than a signal on Linux.
