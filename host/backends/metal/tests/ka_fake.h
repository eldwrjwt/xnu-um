/*
 * P-MTL-KA test: the control block test_ka.c and fake_metald.c share, at offset 0 of the GPU memfd (the fake maps
 * it from its CONFIG). The test sets the behaviour; the fake counts what it got. Test builds only.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef KA_FAKE_H
#define KA_FAKE_H
#include <stdint.h>

#define KA_MAGIC 0x4b41464bu
struct ka_ctl {
	uint32_t magic;
	uint32_t close_delay_ms[64];   /* per slot: how long "the main thread" works on its close */
	uint32_t release_delay_ms, stats_delay_ms;
	uint32_t noack_close;          /* slot + 1 whose close is never answered (it blocks the queue, as a stuck main
	                                  thread would); 0: none */
	uint32_t dup_acks;             /* 1: every forwarded ACK is sent twice */
	uint32_t junk_acks;            /* 1: before every forwarded ACK, one for an unknown seq and one with the wrong type */
	uint32_t stale_ack;            /* 1: right after its CONFIG ACK, an ACK for last_seq (a seq of the previous
	                                  generation) */
	uint32_t model;                /* 1: memory objects as metald keeps them (by id & 63): an import of a whole object
	                                  -17, a release of none -2; 0: every import and release answers 0 */
	uint32_t refuse_pkt;           /* n > 1: the n-th packet of an object is refused -EBUSY (once; the fake clears it),
	                                  as metald's order guard refuses; earlier packets stay mapped */
	uint32_t stop_after_refuse;    /* 1: after that refusal the fake answers nothing more (a stuck helper) */
	uint32_t exit_after_config;    /* n > 0: the fake's n-th start (starts == n) exits right after its CONFIG ACK */
	/* written by the fake */
	uint32_t starts, pid, last_seq;
	uint32_t got[32], acked[32];   /* by message type (< 32) */
	uint32_t obj_pkts[64];         /* model: packets mapped per object (0: none) */
	uint32_t obj_full[64];         /* model: 1 = the last packet came */
	uint32_t refused, partial_released;   /* refusals done; releases that dropped a partly mapped object */
};
#endif
