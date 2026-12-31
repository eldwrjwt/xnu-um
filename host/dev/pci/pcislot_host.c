/* The slot's host half (umpci_host.c) built with the runtime's sandboxed helper spawn (core/helper.c): the device
 * gets /dev/null as stdin, the socket as fd 3 and nothing else, a short fixed environment, PDEATHSIG tied to the
 * helper's supervisor thread, its own user+net+ipc+mount namespaces (required).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#define UMPCI_USE_HELPER 1
#include "umpci_host.c"
