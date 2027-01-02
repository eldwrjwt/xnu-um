# The interface between kernel and host

The XNU kernel and the Linux host program meet in one place: the headers in `include/um/`. The headers are the
contract. This page lists the entries by subject, because in the headers they stand in the order they were added, and
that order can never change.

| Header | What is in it |
|---|---|
| `hostops.h` | `struct um_hostops`, the main table; boot information; structs for registers, events and files |
| `hostops_b.h` | `struct um_slot_ops_b1`: CPU slots, kernel threads without a vCPU, and all calls of fast mode |
| `hostops_d.h` | shape D, a prototype: five entries at byte 1024 of the main table |
| `dev_*.h` | the shared-memory protocols of the devices |

## Rules

- No variable arguments, fixed-width types, no struct by value.
- A signed result is 0 or more for success, or minus a Darwin errno. Exceptions are stated in the header.
- New entries go to the end of a table and are optional. The kernel tests the table's `size` and then the pointer for
  NULL before it uses one.
- An entry never moves and is never reused. The size of `struct um_hostops` is 672 bytes today; it must stay below 1024,
  where shape D starts.
- The host calls the kernel only through entries the kernel registered.
- Both sides include the same header. There are no copies, except the generated list for arm64 (see the end).

## Contexts

The tag names the widest context the kernel may call an entry from. The same tag stands beside the entry in the header.

| Tag | Meaning |
|---|---|
| IRQ | from an interrupt, interrupts masked, spin locks held. Short, waits for no guest thread |
| SPIN | spin lock held and interrupts masked, but not from an interrupt. Can take microseconds or wait for a lock of the host |
| SLEEP | only from a thread that may block: interrupts on, no spin lock held |
| BOOT | once, while the kernel starts |
| IDLE | only from the CPU's idle loop |
| POLL | not from an interrupt, no spin lock held; may switch threads |
| ANY | anywhere; does not return |

Nothing checks the tags at run time.

## Main table: threads, CPUs, time, interrupts

| Entry | Context | Note |
|---|---|---|
| `now_ns`, `wall_ns`, `cpu_self`, `cpu_set_base` | IRQ | no lock |
| `timer_arm` | IRQ | a store; may wake the timer thread |
| `cpu_kick`, `cpu_wake` | IRQ | signal or futex wake |
| `lock_park` | SPIN; wake: IRQ | with a deadline it puts the vCPU to sleep on purpose, for a lock waiter only; deadline 0 wakes |
| `irq_poll` | POLL | runs the interrupt entry |
| `cpu_idle` | IDLE | sleeps until an interrupt or the deadline |
| `cpu_start` | SLEEP | creates a host thread |
| `set_irq_entry`, `set_preempt_trampoline` | BOOT | |
| `set_kfault_entry`, `set_kfault_entry_regs` | BOOT | the registered entry may block |
| `set_ktrap_entry` | BOOT | the registered entry may not block |
| `uthread_create`, `uthread_destroy` | SLEEP | |
| `uthread_run` | SLEEP | blocks the vCPU until the program traps |
| `uthread_kick` | IRQ | only wakes |

## Main table: memory

| Entry | Context | Note |
|---|---|---|
| `kmem_map_phys`, `kmem_unmap`, `kmem_protect`, `kmem_map_lazy` | SPIN | called under the pmap lock. A Linux map call and a mutex of the host |
| `kmem_pte_install`, `kmem_pte_zap` | SPIN | take no mutex of the host |
| `kmem_reserve` | SLEEP | used at boot only |
| `icache_sync` | IRQ | |
| `as_batch`, `as_batch2` | SPIN | one round trip to the guest process, under the address space's mutex. The kernel no longer calls `as_batch2` |
| `as_map`, `as_unmap`, `as_protect` | SPIN | the kernel calls none of them today, it uses `as_batch` |
| `as_create`, `as_destroy` | SLEEP | make or end a host process |
| `phys_discard` | SLEEP | up to hundreds of microseconds |
| `nat_alloc`, `nat_free`, `nat_mincore` | SLEEP | native window |
| `nat_resident`, `nat_swap_state` | IRQ | constant time |

## Main table: files

| Entry | Context | Note |
|---|---|---|
| `hfs_root`, `hfs_lookup`, `hfs_getattr`, `hfs_setattr`, `hfs_setattr2`, `hfs_statfs`, `hfs_close` | SLEEP | all of these do file I/O and take mutexes of the host |
| `hfs_read`, `hfs_write`, `hfs_write2`, `hfs_fsync`, `hfs_fsync2` | SLEEP | |
| `hfs_create`, `hfs_remove`, `hfs_rename`, `hfs_link`, `hfs_readlink` | SLEEP | |
| `hfs_readdir`, `hfs_readdirplus`, `hfs_readdirplusx` | SLEEP | |
| `hfs_getxattr`, `hfs_setxattr`, `hfs_listxattr`, `hfs_removexattr` | SLEEP | |
| `hfs_dax_map`, `hfs_dax_unmap`, `slide_share` | SLEEP | pages of host files in the file window |
| `slide_share_commit` | never called | dead slot, the host answers -EROFS |

## Main table: devices, PCI, console, boot

| Entry | Context | Note |
|---|---|---|
| `dev_open`, `dev_close` | SLEEP | start or stop threads of the device |
| `dev_notify` | SPIN for net0; else SLEEP | net0, display0's queue 1: an eventfd write; display0's queue 0 may draw |
| `pci_slot_info` | IRQ | |
| `pci_mmio` | SPIN | far longer than any other SPIN entry: its turn plus up to 250 ms by default |
| `pci_msi_take` | IRQ | one atomic exchange |
| `console_write`, `console_read`, `console_winsize` | SPIN | writing to a slow terminal can block |
| `host_abort`, `host_exit` | ANY | |
| `boot_ext`, `boot_phase` | BOOT | |
| `smc_read_key` | IRQ | the values can be secret: never log them |

## arm64 only

These two end the table on arm64 (`UM_HOSTOPS_TEXT_COPY`, `UM_HOSTOPS_TEXT_SITES`). On x86_64 they do not exist.

| Entry | Context | Note |
|---|---|---|
| `text_copy` | SLEEP | after XNU's check of the page and before it is mapped with execute |
| `text_sites` | SLEEP | the kernel checks the list like any input |

## Slot table: CPU slots and kernel threads

The host offers this table only when shape B or fast mode is on.

| Entry | Context | Note |
|---|---|---|
| `slot_claim` | SLEEP; IRQ with UM_SLOT_NOWAIT | |
| `slot_release`, `slot_keep`, `slot_reclaim` | SPIN | only by the thread that owns the slot |
| `set_slot_entry` | BOOT | the registered entry may not block |
| `host_yield`, `kb_futex_wake` | SPIN | |
| `kb_futex_wait` | SLEEP, no slot | the caller has given its slot back |
| `kb_thread_create`, `kb_thread_create_as` | SLEEP | |
| `uthread_run_b` | SLEEP | |
| `slot_where` | SLEEP | for the record of long waits only; sends a signal to the threads it asks |
| `uthread_cpu_ns` | SLEEP | only by the thread that runs that user thread |

## Slot table: fast mode

NULL unless the host was built with `make fast` and runs in fast mode.

| Entry | Context | Note |
|---|---|---|
| `ip_as_create`, `ip_as_create2`, `ip_as_clone` | SLEEP | |
| `ip_self`, `ip_as_own` | SPIN | |
| `ip_kmem_unmap_lazy` | SPIN | other processes drop the mapping later |
| `ip_kmem_map_wait` | SLEEP | called before the pmap lock, so that the map call under it has nothing to wait for |
| `ip_heap_region`, `ucopy_range` | BOOT | |
| `hosted_take`, `hosted_give`, `hand_give` | SLEEP | copy pages between XNU's memory and Linux's |
| `hosted_present`, `hosted_unshared`, `hosted_pages`, `hosted_lazy`, `mapped_present` | SLEEP | count pages |
| `hosted_advise`, `hosted_fold` | SLEEP | |
| `hosted_anon` | SPIN | waits for nothing, but reads a /proc file |
| `fs_open`, `fs_close` | SLEEP | |
| `ip_heap_probe`, `self_cpu`, `self_slept`, `self_lk`, `fs_maps` | SLEEP, test | for test kernels only |

## Shape D (prototype)

| Entry | Context | Note |
|---|---|---|
| `uevq_open`, `uthread_run2`, `uthread_collect`, `uthread_set_nice` | SLEEP | |
| `uevq_pop` | IRQ | |

## Known weak points

These follow from the code. How much they cost in practice is not known.

1. `kmem_map_phys`, `kmem_unmap` and `kmem_protect` run under the pmap lock and take the memory lock of
   `host/mem/mem.c`. `nat_free` holds a lock of its own (`host/mem/memnat.c`) while it punches its file, so one punch
   can stop every `nat_alloc` and `nat_free`.
2. `kmem_map_phys` of file-window pages and `as_batch` also take the lock of `host/mem/dax.c`. It is held during a map
   call and, about once every 256 files, while all of /proc/self/maps is read.

## When you change it

1. Append the entry, with its context tag, its rules and a size check. Add it to the table above. Write `UM_HCALL` on
   the pointer, on each function pointer among its arguments, and on the host's function. It is empty on Linux; a host
   whose compiler calls functions in another way needs it. A forgotten one is a compile error there, and here with
   `make -C host CC='gcc -DUM_HCALL="__attribute__((ms_abi))"'` on x86_64.
2. Regenerate `xnu/machine/um/arm64/generated/um_hostops_fields.h` with `xnu/machine/um/tools/gen-hostops-fields.py`
   (its header says how). The arm64 kernel signs every pointer again and needs the full list; its build stops when the
   list is too short.
3. Build host and kernel from the same headers, and name both sums when you test.
