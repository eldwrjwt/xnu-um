# arm64 SKAS backend: planned (not implemented)

SPDX-License-Identifier: BSD-2-Clause-Patent

These are design findings from reading the Linux 6.12 arm64 sources. None of them has been run
on the VM yet. Everything here is **planned**.

* **Do not use PTRACE_SYSEMU for Darwin `svc`.** On arm64, `report_syscall()` overwrites x7 with
  the entry/exit flag for the duration of the stop. The real x7 cannot be read, and writes to it are
  discarded. Darwin passes an 8th argument in x7: `mach_msg2_trap`, `kevent_id` and `kevent_qos`
  all use x0..x7. Also, if `w8 == -1`, `el0_svc_common` sets x0 = -ENOSYS before any stop, so
  `orig_x0` is lost.
  * Planned instead: a per-thread seccomp filter returning `SECCOMP_RET_TRAP` for every syscall
    from Darwin threads, plus ptrace.
  * The SIGSYS signal-delivery-stop gives the tracer intact registers: `syscall_rollback` restores
    x0, and x7 is not touched.
  * `si_call_addr` gives the pc after the svc. This is robust even when x0 looks like -ERESTART*,
    because do_signal may rewind pc before the stop.
  * The svc immediate comes from the instruction at `si_call_addr - 4` (PTRACE_PEEKTEXT).
  * To verify on the VM: x7 nobbling under SYSEMU, and RET_TRAP register state.
* Faults: the ESR is in the sigframe `esr_context`. Use the same stub-handler technique as x86_64
  (resume with SIGSEGV on a scratch sp, the handler's first instruction is `brk`/svc, then read
  `esr_context`). The alternative is decoding loads and stores at pc. The handler path is preferred
  because it is exact.
* TLS: Darwin TSD → Linux TPIDR_EL0 via `NT_ARM_TLS`. `mrs tpidrro_el0` is rewritten to
  `mrs tpidr_el0` by pmap_um. If `NT_ARM_TLS` is 16 bytes (SME present), TPIDR2_EL0 can hold
  Darwin's `tpidr_el0` exactly, instead of rewriting reads to `movz #0`.
* PAC: `prctl(PR_PAC_SET_ENABLED_KEYS, APIA|APIB|APDA|APDB, 0)` in the stub before any Darwin code.
  Clone children inherit it. To be verified with a braa/retaa/ldraa/autia/pacia test blob on the VM.
* Stub window: above Darwin's range (0x8000_0000_0000 and up), outside Linux's default mmap/stack
  placement.
* The mailbox, spawner, tracer-per-thread, kick and filter design carries over unchanged from
  x86_64 (`../x86_64/`).
* **Memory ordering of queued batches (P-PERF3 / P-BF1).** x86_64 relies on TSO: the mm thread stores MR_FSEQ, then
  MR_DONE, then a locked xchg of the slot's RS_MMD; the ring handler loads RS_MMD, then MR_FSEQ. An arm64 stub must
  store-release RS_MMD (stlr, after the MR_FSEQ and MR_DONE stores) and the handler must load-acquire it (ldar)
  before it reads MR_FSEQ; otherwise a thread could return to user code past a failed teardown op. The invariant to
  keep: no thread of a task reaches user code before the host has read the result of a batch queued for it
  (DESIGN.md, User execution).
