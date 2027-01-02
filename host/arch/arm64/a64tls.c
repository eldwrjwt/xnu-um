/*
 * the kernel's current-thread slot, 8 bytes at thread pointer + UM_A64_TLS_KTHREAD in every host
 * thread (zero until the machine layer stores a thread there). It must be the first thread-local object of the
 * program: this file is first on the link line, and um_arch_init() checks the offset.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdint.h>

__thread uint64_t um_a64_kthread __attribute__((section(".tdata"), aligned(16), tls_model("local-exec"), used)) = 0;
