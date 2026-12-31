/*
 * P-BI1 boot_ext: boot parameters that used to travel as um_* boot-args (include/um/hostops.h struct um_boot_ext).
 * main.c fills the source values; um_boot_ext_build() is pure (unit-tested by tests/test_boot_ext.c).
 *
 * Tunables: every user-given boot-arg word "um_<key>=<value>" is copied, in order, as one NUL-terminated string into
 * the tunables block, which ends with an extra NUL. If a key repeats, only the first copy is kept, the same one
 * PE_parse_boot_argn finds. Words that do not fit are left out with a count (they stay in boot-args, where kernels
 * look second).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "runtime_int.h"
#include <um/hostops_b.h>
/* cpu.c; weak: unit tests link bootext.c without it (no slots) */
extern uint32_t um_slots_n(void) __attribute__((weak));
extern uint32_t um_slots_allow(void) __attribute__((weak));
extern const struct um_slot_ops *um_slots_ops(void) __attribute__((weak));
#include <string.h>

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

/* is the key of word w (up to '=') already in the block [t, t+used)? */
static int has_key(const char *t, size_t used, const char *w, size_t klen)
{
	for (size_t o = 0; o < used;) {
		size_t l = strlen(t + o);
		if (l > klen && !memcmp(t + o, w, klen) && t[o + klen] == '=')
			return 1;
		o += l + 1;
	}
	return 0;
}

int um_boot_ext_build(struct um_boot_ext *e, const struct um_boot_ext_src *s, unsigned *dropped)
{
	memset(e, 0, sizeof(*e));
	e->size = UM_BOOTEXT_BASE_SIZE;   /* P-SB0: the slot fields only when shape B is on */
	e->kext_info = s->kext_info;
	if (s->dax_size) {
		e->dax_base = s->dax_base;
		e->dax_size = s->dax_size;
	}
	if (s->slide_size) {
		e->slide_base = s->slide_base;
		e->slide_size = s->slide_size;
	}
	if (s->gpu_size) {
		e->gpu_base = s->gpu_base;
		e->gpu_size = s->gpu_size;
		e->flags |= UM_BOOTEXT_HAVE_GPU;
	}
#ifdef UM_BOOTEXT_HAVE_NATIVE
	if (s->nat_size) {   /* P-G1 */
		e->nat_base = s->nat_base;
		e->nat_size = s->nat_size;
		e->flags |= UM_BOOTEXT_HAVE_NATIVE;
	}
#endif
	unsigned n = 0, drop = 0;
	size_t used = 0, cap = sizeof(e->tunables) - 1; /* the last byte is the block's terminating NUL */
	for (const char *p = s->user_bootargs ? s->user_bootargs : ""; *p;) {
		while (is_space(*p))
			p++;
		const char *w = p;
		while (*p && !is_space(*p))
			p++;
		size_t len = (size_t)(p - w);
		if (len < 5 || memcmp(w, "um_", 3))
			continue;
		const char *eq = memchr(w, '=', len);
		if (!eq || eq == w + 3)
			continue;
		size_t klen = (size_t)(eq - w);
		if (has_key(e->tunables, used, w, klen))
			continue;
		if (used + len + 1 > cap) {
			drop++;
			continue;
		}
		memcpy(e->tunables + used, w, len);
		used += len + 1; /* NUL already there (memset) */
		n++;
	}
	if (dropped)
		*dropped = drop;
	return (int)n;
}

/* P-SB0 (shape B B0, XNU_UM_SHAPE_B=1): the slot fields after the base; off, size stays UM_BOOTEXT_BASE_SIZE */
static struct um_boot_ext g_ext;

/* host/user/skas/um_skas.h; weak: hosts and tests linked without the engine (aarch64 too) never set the bit */
int __attribute__((weak)) um_skas_stub_gone(void);

const struct um_boot_ext *um_boot_ext_get(void) { return &g_ext; }

int um_boot_ext_init(const struct um_boot_ext_src *s)
{
	unsigned drop = 0;
	int n = um_boot_ext_build(&g_ext, s, &drop);
	if (um_slots_n && um_slots_n()) {
		g_ext.nslots = um_slots_n();
		g_ext.allow_cpus = um_slots_allow();
		g_ext.slot_ops = um_slots_ops();
		g_ext.size = UM_BOOTEXT_SLOTS_SIZE;
	}
#if defined(UM_BOOTEXT_AS_ADDITIVE) && defined(__x86_64__)
	/* P-AS1b: the x86_64 skas as_batch masks every op with UM_AS_OP_MASK before validating it, so it accepts
	   UM_AS_OP_ADDITIVE (whether it uses it depends on XNU_UM_AS_DEFER) */
	g_ext.flags |= UM_BOOTEXT_AS_ADDITIVE;
#endif
#ifdef UM_BOOTEXT_STUB_GONE
	/* P-ZG2: only the backend that runs the uthreads can promise it; the x86_64 skas engine does (um_skas.h).
	   The in-process backend keeps it too in this build: ip_down_check in skas_x86_64.c. */
	if (um_skas_stub_gone && um_skas_stub_gone()) {
		g_ext.flags |= UM_BOOTEXT_STUB_GONE;
		um_log("boot_ext: STUB_GONE set (no thread of a task reported dead or destroyed can run user code)");
	}
#endif
	if (drop)
		um_log("boot_ext: %u um_* tunables did not fit in %zu bytes (still in boot-args)", drop,
		       sizeof(g_ext.tunables));
	return n;
}
