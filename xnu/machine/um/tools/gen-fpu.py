#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate x86_64/um_fpu.c from xnu-12377.121.6 osfmk/i386/fpu.c (hardware-free FPU layer).

xnu-um user FP state lives in the host stub thread; thread->machine.ifps is an opaque copy in the
host's standard XSAVE format, exchanged with ops->uthread_run (hostops.h) by x86_64/um_trap.c.
The kernel never executes xsave/xrstor/fxrstor/xsetbv/fninit/ldmxcsr/vzeroall on the vCPU and never
toggles CR0.TS meaningfully. All threads use the widest xstate the host enabled (no #UD-driven
AVX-512 promotion). Every function whose body touches FP hardware is replaced; the thread_get/set_state
conversions (fpu_set_fxstate / fpu_get_fxstate / fpu_dup_fxstate) stay Apple's code, plus a dirty
notification. Each replaced body is checked against the sha256 of the original text: the generator
fails on source drift. Usage: gen-fpu.py <xnu src root> <out>"""
import hashlib
import sys

src_root, out = sys.argv[1], sys.argv[2]
s = open(src_root + '/osfmk/i386/fpu.c').read()


def die(msg):
    sys.exit('gen-fpu: ' + msg)


def sub(old, new, count=1):
    global s
    if s.count(old) != count:
        die('pattern found %d times (want %d):\n%s' % (s.count(old), count, old[:300]))
    s = s.replace(old, new)


def body(sig, sha, new):
    """replace the body ({ ... } at column 0) of the function whose signature line is `sig`"""
    global s
    key = '\n' + sig + '\n'
    if s.count(key) != 1:
        die('signature not found exactly once: ' + sig)
    i = s.index(key)
    j = s.index('\n{\n', i) + 1
    k = s.index('\n}\n', j) + 2
    h = hashlib.sha256(s[j:k].encode()).hexdigest()[:16]
    if h != sha:
        die('body of %s changed (sha %s, expected %s)' % (sig, h, sha))
    s = s[:j] + new.strip('\n') + '\n' + s[k:]


body('fp_state_size(xstate_t state)', 'f0af5d343117c0b0', '''
{
	/* xnu-um: the capability state's save area holds the whole host XSAVE image (um_fpu_area) */
	switch (state) {
	case FP:
		return sizeof(struct x86_fx_thread_state);
	case AVX:
		if (fpu_capability == AVX && um_fpu_area != 0) {
			return um_fpu_area;
		}
		return sizeof(struct x86_avx_thread_state);
	case AVX512:
		if (fpu_capability == AVX512 && um_fpu_area != 0) {
			return um_fpu_area;
		}
		return sizeof(struct x86_avx512_thread_state);
	default:
		panic("bad state %d", state);
	}
}''')

# the AVX-512 components lie where the host's CPUID says, not where Intel's layout in fp_reg.h has them
sub('''#define AVX512_OFFSET   offsetof(struct x86_avx512_thread_state, x_Opmask)

SECURITY_READ_ONLY_LATE(uint32_t) fp_avx512_offset = AVX512_OFFSET;
''', '''static struct um_fpu_avx512_off um_fpu_avx512;  /* xnu-um: offsets in the image, set by init_fpu */
''')
body('fp_avx512_get(struct x86_avx512_thread_state *iavx)', 'a0eccfeb3203bcba', '''
{
	uint8_t *img = (uint8_t *)iavx;

	return (struct fp_avx512) {
		       .x_Opmask = (uint64_t *)(void *)(img + um_fpu_avx512.opmask),
		       .x_ZMM_Hi256 = (reg256_t *)(void *)(img + um_fpu_avx512.zmm_hi256),
		       .x_Hi16_ZMM = (reg512_t *)(void *)(img + um_fpu_avx512.hi16_zmm),
	};
}''')
sub('''	switch (fp_avx512_offset) {
	case AVX512_OFFSET:
		kprintf("x_YMM_Hi128: %lu\\n",
		    offsetof(struct x86_avx512_thread_state, x_YMM_Hi128));
		kprintf("x_Opmask:    %lu\\n",
		    offsetof(struct x86_avx512_thread_state, x_Opmask));
		kprintf("x_ZMM_Hi256: %lu\\n",
		    offsetof(struct x86_avx512_thread_state, x_ZMM_Hi256));
		kprintf("x_Hi16_ZMM:  %lu\\n",
		    offsetof(struct x86_avx512_thread_state, x_Hi16_ZMM));
		break;
	default:
		break;
	}
''', '''	kprintf("x_Opmask @%u, x_ZMM_Hi256 @%u, x_Hi16_ZMM @%u\\n",
	    um_fpu_avx512.opmask, um_fpu_avx512.zmm_hi256, um_fpu_avx512.hi16_zmm);
''')

body('configure_mxcsr_capability_mask(x86_ext_thread_state_t *fps)', 'e35c5d970e8f87fe', '''
{
	/*
	 * xnu-um: no fninit/fxrstor/xsave on the vCPU. The MXCSR mask is read with FXSAVE into a
	 * scratch buffer (unprivileged, does not change any register: the host's own FP state stays
	 * intact); the initial image is built in software (um_fpu_core.h).
	 */
	static struct x86_fx_thread_state probe __attribute__((aligned(64)));

	assert(ALIGNED(fps, 64));
	bzero(&probe, sizeof(probe));
	fxsave64(&probe);
	mxcsr_capability_mask = probe.fx_MXCSR_MASK;
	if (mxcsr_capability_mask == 0) {
		mxcsr_capability_mask = 0xffbf;
	}
	um_fpu_default_image(um_fpu_default_img, um_fpu_area, mxcsr_capability_mask);
	bcopy(um_fpu_default_img, fps, sizeof(*fps));
	fps->fx.fp_valid = TRUE;
	fps->fx.fp_save_layout = fpu_YMM_capable ? XSAVE64 : FXSAVE64;
	((struct x86_fx_thread_state *)(void *)um_fpu_default_img)->fp_valid = TRUE;
	((struct x86_fx_thread_state *)(void *)um_fpu_default_img)->fp_save_layout = fps->fx.fp_save_layout;
}''')

body('init_fpu(void)', 'abbc7e755760d093', '''
{
	/*
	 * xnu-um: the host (Linux) already enabled FXSR/XSAVE and chose XCR0; read it with xgetbv
	 * (unprivileged when CR4.OSXSAVE). No CR0/CR4 writes, no fninit, no xsetbv.
	 * Every thread gets the widest enabled state: fpu_default = fpu_capability.
	 */
	static boolean_t is_avx512_enabled = TRUE;      /* read by the first CPU, for all of them */
	uint32_t off[32], sz[32], r[4];
	int have_xsave = (cpuid_features() & CPUID_FEATURE_XSAVE) != 0;
	int xs;

	if (!(cpuid_features() & CPUID_FEATURE_FXSR)) {
		panic("fpu is not FP_FXSR");
	}
	if (cpu_number() == boot_cpu_id && (cpuid_leaf7_features() & CPUID_LEAF7_FEATURE_AVX512F)) {
		PE_parse_boot_argn("avx512", &is_avx512_enabled, sizeof(boolean_t));
	}
	um_fpu_xcr0 = have_xsave ? xgetbv(XCR0) : (UM_XCR0_X87 | UM_XCR0_SSE);
	bzero(off, sizeof(off));
	bzero(sz, sizeof(sz));
	if (have_xsave) {
		for (uint32_t i = 2; i < 32; i++) {
			if (um_fpu_xcr0 & (1ull << i)) {
				um_x86_cpuid(0xd, i, r);
				sz[i] = r[0];
				off[i] = r[1];
			}
		}
	}
	xs = um_fpu_select_xstate(have_xsave,
	    is_avx512_enabled && (cpuid_leaf7_features() & CPUID_LEAF7_FEATURE_AVX512F) != 0, um_fpu_xcr0);
	if (!um_fpu_layout_ok(xs, off, sz, UM_XSAVE_MAX)) {
		panic("xnu-um: host XSAVE layout not usable (xstate %d, ymm @%u+%u, opmask @%u+%u, zmm_hi256 @%u+%u, hi16_zmm @%u+%u)",
		    xs, off[2], sz[2], off[5], sz[5], off[6], sz[6], off[7], sz[7]);
	}
	um_fpu_avx512 = (struct um_fpu_avx512_off){ .opmask = off[5], .zmm_hi256 = off[6], .hi16_zmm = off[7] };
	fpu_capability = fpu_default = (xstate_t)xs;
	um_fpu_xsave_host = have_xsave ? um_fpu_std_size(um_fpu_xcr0, off, sz) : sizeof(struct x86_fx_thread_state);
	if (xs == UM_XSTATE_FP) {
		um_fpu_xsave_host = sizeof(struct x86_fx_thread_state);
	}
	um_fpu_area = um_fpu_area_size(xs == AVX512 ? sizeof(struct x86_avx512_thread_state) :
	    xs == AVX ? sizeof(struct x86_avx_thread_state) : sizeof(struct x86_fx_thread_state), um_fpu_xsave_host);
	if (um_fpu_area > UM_XSAVE_MAX || um_fpu_area > sizeof(um_fpu_default_img)) {
		panic("xnu-um: host XSAVE image of %u bytes exceeds UM_XSAVE_MAX", um_fpu_area);
	}
	/* from every CPU: each one sets the kernel-wide values above, and they must be the first one's */
	kprintf("fpu_state: CPU%d: %s, state_size: %d (xnu-um: host xcr0 0x%llx, xsave image %u bytes, avx-512 parts @%u/%u/%u)\\n",
	    cpu_number(), xstate_name[fpu_capability], fp_state_size(fpu_capability), um_fpu_xcr0, um_fpu_xsave_host,
	    um_fpu_avx512.opmask, um_fpu_avx512.zmm_hi256, um_fpu_avx512.hi16_zmm);
	current_cpu_datap()->cpu_xstate = fpu_default;
}''')

body('fpu_load_registers(void *fstate)', 'c1e2ae56d8806c78', '''
{
	/* xnu-um: user FP registers are never loaded on the vCPU */
	(void)fstate;
	panic("xnu-um: fpu_load_registers");
}''')
sub('static void\nfpu_load_registers(void *fstate)\n', '__unused static void\nfpu_load_registers(void *fstate)\n')

body('fpu_store_registers(void *fstate, boolean_t is64)', 'c796eb6ccba6f7a7', '''
{
	/* xnu-um: user FP registers are never live on the vCPU */
	(void)fstate; (void)is64;
	panic("xnu-um: fpu_store_registers");
}''')
sub('static void\nfpu_store_registers(void *fstate, boolean_t is64)\n',
    '__unused static void\nfpu_store_registers(void *fstate, boolean_t is64)\n')

body('fpu_switch_context(thread_t old, thread_t new)', '7bc1fe638ba1b371', '''
{
	/* xnu-um: nothing is live on the vCPU (the state stays in the host stub thread / ifps) */
	(void)old;
	current_cpu_datap()->cpu_xstate = new ? thread_xstate(new) : fpu_default;
}''')

body('fpu_free(thread_t thread, void *fps)', '665f50754f802399', '''
{
	pcb_t   pcb = THREAD_TO_PCB(thread);

	/* xnu-um: called only from machine_thread_destroy: release the host uthread too */
	um_trap_thread_gone(thread);
	fp_state_free(fps, pcb->xstate);
	pcb->xstate = UNDEFINED;
}''')

body('fpinit(void)', 'c6cee7680f7c6a84', '''
{
	/* xnu-um: no fninit/ldmxcsr/vzeroall on the vCPU (would leak into host code) */
}''')

body('fpnoextflt(void)', '51a4e87a89fe08cd', '''
{
	/* xnu-um: #NM never reaches the kernel (CR0.TS is not real); just make sure ifps exists */
	(void)um_fpu_thread_image(current_thread());
}''')

body('fpextovrflt(void)', '390e42cd401de053', '''
{
	thread_t        thr_act = current_thread();
	pcb_t           pcb;
	struct x86_fx_thread_state *ifps;
	xstate_t        xstate = current_xstate();

	if (current_task() == kernel_task) {
		panic("FPU segment overrun exception in kernel thread context");
	}
	/* xnu-um: invalidate the thread's FP state; the next return to user sends a fresh image */
	pcb = THREAD_TO_PCB(thr_act);
	simple_lock(&pcb->lock, LCK_GRP_NULL);
	ifps = pcb->ifps;
	pcb->ifps = 0;
	simple_unlock(&pcb->lock);
	um_trap_fp_changed(thr_act);
	if (ifps) {
		fp_state_free(ifps, xstate);
	}
}''')

body('fp_save(', '9c31ac61651e88b4', '''
{
	/* xnu-um: ifps is refreshed after every uthread_run, it is always the valid copy */
	pcb_t pcb = THREAD_TO_PCB(thr_act);
	struct x86_fx_thread_state *ifps = pcb->ifps;

	assert(ifps != 0);
	if (ifps != 0) {
		ifps->fp_valid = TRUE;
	}
}''')

body('fp_load(', 'ff65dafddd89fc1c', '''
{
	/* xnu-um: the host loads the image on the next uthread_run */
	pcb_t pcb = THREAD_TO_PCB(thr_act);
	struct x86_fx_thread_state *ifps = pcb->ifps;

	assert(ifps);
	ifps->fp_valid = TRUE;
}''')

body('fpu_savearea_promote_avx512(thread_t thread)', 'ce00f0099c526fed', '''
{
	/* xnu-um: threads are created with the widest state; promotion (xsetbv) cannot happen */
	(void)thread;
	panic("xnu-um: fpu_savearea_promote_avx512");
}''')

body('fpUDflt(user_addr_t rip)', '198c5af6a087371e', '''
{
	/* xnu-um: no on-demand AVX-512: every #UD is a real #UD */
	(void)rip;
	return 1;
}''')

body('fp_setvalid(boolean_t value)', '9d60672e725b270c', '''
{
	thread_t        thr_act = current_thread();
	struct x86_fx_thread_state *ifps = thr_act->machine.ifps;

	/*
	 * Bare metal: sendsig() calls ml_fp_setvalid(FALSE) so the next FP use fninit's the registers
	 * (the signal handler starts with the initial FP state); sigreturn's ml_fp_setvalid(TRUE) precedes
	 * thread_setstatus of the saved FP state. xnu-um: FALSE resets the image to the initial state.
	 */
	if (ifps && value == FALSE) {
		bcopy(um_fpu_default_img, ifps, fp_state_size(thread_xstate(thr_act)));
		ifps->fp_valid = TRUE;
		ifps->fp_save_layout = fpu_YMM_capable ? XSAVE64 : FXSAVE64;
		um_trap_fp_changed(thr_act);
	}
}''')

# fpu_set_fxstate: the image stays valid ("in memory"), tell um_trap.c the host copy is stale
sub('''		ifps->fp_valid = old_valid;

		if (old_valid == FALSE) {
			boolean_t istate = ml_set_interrupts_enabled(FALSE);
			ifps->fp_valid = TRUE;
			/* If altering the current thread's state, disable FPU */
			if (thr_act == current_thread()) {
				set_ts();
			}

			ml_set_interrupts_enabled(istate);
		}
''', '''		(void)old_valid;
		ifps->fp_valid = TRUE;          /* xnu-um: ifps is always the valid copy */
		um_trap_fp_changed(thr_act);    /* send it with the next uthread_run */
''')
sub('''		if (ifps != 0) {
			fp_state_free(ifps, thr_xstate);
		}
	} else {''', '''		if (ifps != 0) {
			fp_state_free(ifps, thr_xstate);
		}
		um_trap_fp_changed(thr_act);    /* xnu-um: initial state on the next return to user */
	} else {''')

# one zone when the default state already is AVX-512
sub('''	if (fpu_ZMM_capable) {
		ifps_zone[AVX512] = zone_create(''', '''	if (fpu_ZMM_capable && fpu_default != AVX512) {
		ifps_zone[AVX512] = zone_create(''')

# helpers for um_trap.c, appended
s += '''
/* ======================= xnu-um additions ======================= */

/* bytes of the image exchanged with the host (standard XSAVE size for the host's XCR0) */
uint32_t
um_fpu_xfer_size(void)
{
	uint32_t n = um_fpu_xsave_host;
	if (n > um_fpu_area) {
		n = um_fpu_area;
	}
	return n > UM_XSAVE_MAX ? UM_XSAVE_MAX : n;
}

uint32_t
um_fpu_area_bytes(void)
{
	return um_fpu_area;
}

/*
 * The thread's FP image, allocated with the initial state if the thread has none yet (new thread,
 * after exec or a reset). May block: call with interrupts enabled.
 */
void *
um_fpu_thread_image(thread_t thread)
{
	pcb_t pcb = THREAD_TO_PCB(thread);
	xstate_t xstate = thread_xstate(thread);
	struct x86_fx_thread_state *ifps;

	if (pcb->ifps != NULL) {
		return pcb->ifps;
	}
	ifps = fp_state_alloc(xstate);
	bcopy(um_fpu_default_img, ifps, fp_state_size(xstate));
	ifps->fp_valid = TRUE;
	ifps->fp_save_layout = fpu_YMM_capable ? XSAVE64 : FXSAVE64;

	simple_lock(&pcb->lock, LCK_GRP_NULL);
	if (pcb->ifps == NULL) {
		pcb->ifps = ifps;
		pcb->xstate = xstate;
		ifps = NULL;
	}
	simple_unlock(&pcb->lock);
	if (ifps != NULL) {
		fp_state_free(ifps, xstate);
	}
	um_trap_fp_changed(thread);
	return pcb->ifps;
}

/* image returned by uthread_run -> ifps (keeps fp_valid / fp_save_layout) */
uint32_t
um_fpu_import_image(void *ifps, const uint8_t *img, uint32_t n)
{
	return um_fpu_import((uint8_t *)ifps, fp_state_size(fpu_default), img, n);
}

/* last fixups of an image about to be sent to the host */
void
um_fpu_prepare_send(uint8_t *img, uint32_t size)
{
	um_fpu_sanitize_for_host(img, size, um_fpu_xcr0, mxcsr_capability_mask);
}
'''

# a thread's FP state may still be in the trap layer: fetch it before the saved copy is set, read or duplicated
for tail in ('\tpcb = THREAD_TO_PCB(thr_act);\n', '\tassert(thr_act != THREAD_NULL);\n'):
    sub('\tstate = (x86_float_state64_t *)tstate;\n\n' + tail,
        '\tstate = (x86_float_state64_t *)tstate;\n\tum_trap_fp_sync(thr_act);\n\n' + tail)
sub('\tif (ppcb->ifps == NULL) {\n\t\treturn;\n\t}\n', '\tif (ppcb->ifps == NULL) {\n\t\treturn;\n\t}\n\tum_trap_fp_sync(parent);\n')

lic_end = s.index('@APPLE_OSREFERENCE_LICENSE_HEADER_END@')
lic_end = s.index('*/', lic_end) + 2
s = (s[:lic_end] + '''
/*
 * GENERATED by xnu/machine/um/tools/gen-fpu.py from xnu-12377.121.6 osfmk/i386/fpu.c
 * (xnu-um: hardware-free FPU layer, ifps = host XSAVE image, full XSAVE state for every thread).
 * Do not edit; re-run the generator.
 * UM-COMPONENT: osfmk
 */
#include "um_pv.h"
#include <stdbool.h>
#include <um/hostops.h>
#include "um_fpu_core.h"
/* Apple's FP-hardware helpers stay in the file but are no longer referenced */
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wunused-const-variable"
#pragma clang diagnostic ignored "-Wmissing-noreturn"
_Static_assert(UM_XSTATE_FP == 1 && UM_XSTATE_AVX == 2 && UM_XSTATE_AVX512 == 3, "xstate_t values");
struct thread;
extern void um_trap_fp_changed(struct thread *thread);
extern void um_trap_fp_sync(struct thread *thread);
extern void um_trap_thread_gone(struct thread *thread);
extern void um_x86_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t r[4]);
void *um_fpu_thread_image(struct thread *thread);
uint32_t um_fpu_xfer_size(void);
uint32_t um_fpu_area_bytes(void);
uint32_t um_fpu_import_image(void *ifps, const uint8_t *img, uint32_t n);
void um_fpu_prepare_send(uint8_t *img, uint32_t size);
static uint32_t um_fpu_area;           /* ifps element size for the capability state */
static uint32_t um_fpu_xsave_host;     /* standard XSAVE image size for the host XCR0 */
static uint64_t um_fpu_xcr0;           /* XCR0 as the host enabled it */
static uint8_t  um_fpu_default_img[UM_XSAVE_MAX] __attribute__((aligned(64)));
''' + s[lic_end:])
open(out, 'w').write(s)
