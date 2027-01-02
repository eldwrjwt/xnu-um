<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# User processes on arm64: design notes

For the normal mode, where a user process has nothing of the kernel mapped: not implemented and not tested. The notes
are about Linux 6.12. The files beside this one belong to the fast mode, see [docs/arm64.md](../../../../docs/arm64.md).

- **System calls:** do not use `PTRACE_SYSEMU`. Linux overwrites x7 during the stop, and macOS passes an eighth
  argument there. Use a seccomp filter that answers with SIGSYS: the signal frame has all registers, and `si_call_addr`
  points behind the `svc`.
- **Page faults:** the signal frame has the fault reason (`esr_context`), as the handler on x86_64 has its error code.
- **Thread pointer:** macOS reads `tpidrro_el0`. Rewrite the instruction to `tpidr_el0`, which Linux lets us set
  (`NT_ARM_TLS`).
- **Pointer signatures:** turn all keys off in the stub (`PR_PAC_SET_ENABLED_KEYS`) before macOS code runs.
- **Our own mappings:** above 0x8000_0000_0000, outside the range of macOS.
- **Memory order:** x86_64 code relies on the CPU keeping the order of writes. Here the mm thread must publish the end
  of a batch with store-release after its result, and the ring handler must read it with load-acquire before it reads
  the result. Otherwise a thread could return to user code after a failed unmap.
