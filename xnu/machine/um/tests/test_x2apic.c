/*
 * Host unit test: x2APIC register model (x86_64/um_x2apic_core.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include "../x86_64/um_x2apic_core.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int
main(void)
{
	struct um_x2apic a;
	struct um_x2_action act;

	um_x2apic_reset(&a, 5);
	CHECK(um_x2apic_read(&a, UM_X2_ID, 0) == 5);
	CHECK((um_x2apic_read(&a, UM_X2_VERSION, 0) & 0xff) >= 0x14);   /* lapic_init requires >= 0x14 */
	CHECK(um_x2apic_read(&a, UM_X2_LDR, 0) == ((0u << 16) | (1u << 5)));
	CHECK(um_x2apic_read(&a, UM_X2_LVT_TIMER, 0) & UM_X2_LVT_MASKED);

	/* divide config: 0b1011 = divide by 1, 0b0000 = 2, 0b0011 = 16, 0b1010 = 128 */
	CHECK(um_x2_divisor(0xb) == 1 && um_x2_divisor(0x0) == 2 && um_x2_divisor(0x3) == 16 && um_x2_divisor(0xa) == 128);

	/* masked timer: writing the initial count cancels */
	act = um_x2apic_write(&a, UM_X2_TIMER_ICR, 1000, 0);
	CHECK(act.kind == UM_X2_TIMER_CANCEL);
	/* unmask (one-shot, vector 0xdd), divide by 1, arm 1000 ticks at t=500 */
	act = um_x2apic_write(&a, UM_X2_LVT_TIMER, 0xdd, 0);
	CHECK(act.kind == UM_X2_NONE);
	um_x2apic_write(&a, UM_X2_TIMER_DCR, 0xb, 0);
	act = um_x2apic_write(&a, UM_X2_TIMER_ICR, 1000, 500);
	CHECK(act.kind == UM_X2_TIMER_ARM && act.timer_ticks == 1000);
	CHECK(um_x2apic_read(&a, UM_X2_TIMER_CCR, 800) == 700);
	CHECK(um_x2apic_read(&a, UM_X2_TIMER_CCR, 5000) == 0);
	um_x2apic_write(&a, UM_X2_TIMER_DCR, 0x3, 0);           /* /16 */
	act = um_x2apic_write(&a, UM_X2_TIMER_ICR, 10, 0);
	CHECK(act.kind == UM_X2_TIMER_ARM && act.timer_ticks == 160);
	act = um_x2apic_write(&a, UM_X2_TIMER_ICR, 0, 0);
	CHECK(act.kind == UM_X2_TIMER_CANCEL);
	act = um_x2apic_write(&a, UM_X2_LVT_TIMER, UM_X2_LVT_MASKED | 0xdd, 0);
	CHECK(act.kind == UM_X2_TIMER_CANCEL);

	/* ICR: fixed vector 0xde to apic 2 (x2APIC dest in the high dword) */
	act = um_x2apic_write(&a, UM_X2_ICR, (2ull << 32) | 0xde, 0);
	CHECK(act.kind == UM_X2_IPI && act.vector == 0xde && act.delivery == 0 && act.shorthand == 0 && act.dest == 2);
	CHECK(um_x2_ipi_targets(&act, 5, 2) && !um_x2_ipi_targets(&act, 5, 5));
	CHECK((um_x2apic_read(&a, UM_X2_ICR, 0) & (1u << 12)) == 0);      /* never "send pending" */
	/* NMI to all excluding self */
	act = um_x2apic_write(&a, UM_X2_ICR, (3u << 18) | (4u << 8) | 2, 0);
	CHECK(act.delivery == 4 && act.shorthand == 3);
	CHECK(um_x2_ipi_targets(&act, 5, 0) && !um_x2_ipi_targets(&act, 5, 5));
	/* self IPI register */
	act = um_x2apic_write(&a, UM_X2_SELF_IPI, 0xde, 0);
	CHECK(act.kind == UM_X2_IPI && um_x2_ipi_targets(&act, 5, 5) && !um_x2_ipi_targets(&act, 5, 1));
	/* TPR/PPR */
	um_x2apic_write(&a, UM_X2_TPR, 0x2f, 0);
	CHECK(um_x2apic_read(&a, UM_X2_TPR, 0) == 0x2f && um_x2apic_read(&a, UM_X2_PPR, 0) == 0x20);

	if (fails) {
		printf("test_x2apic: %d failures\n", fails);
		return 1;
	}
	printf("test_x2apic: all passed\n");
	return 0;
}
