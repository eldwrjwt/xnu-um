/*
 * xnu-um x86_64: wrapper TU for osfmk/i386/trap_native.c (panic_64 & co read %cr0-%cr4 through
 * proc_reg.h inlines: paravirtual via um_pv.h). The object replaces trap_native.o.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include "um_pv.h"
#include <i386/trap_native.c>
