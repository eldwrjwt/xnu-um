/*
 * xnu-um-net: the address check in front of libslirp's sockets (natguard.c).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_NET_NATGUARD_H
#define UM_NET_NATGUARD_H

#include "netpol.h"
#include <sys/types.h>

/* the table every connect / send is checked against (kept by the caller) */
void natguard_set(const struct umnp *p);
/* refused calls so far */
unsigned long natguard_refused(void);

#endif
