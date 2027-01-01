/*
 * xnu-um: when is a frame completely drawn? WindowServer writes its picture straight into the display's memory
 * when it draws in software, and tells nobody but kdebug: it calls kdebug_trace at each step of a frame (class
 * 0x31, subclass 0xd0). While somebody looks at the display (UMDISP_HOST_VIEWER, dev_display.h), these events are
 * let into the kernel (um_w_kdebug.c). Without a viewer, and without the switch, programs do not enter the kernel
 * for them.
 *
 * Boot switch um_framedone:
 *   0  off (default)
 *   1  measure: count the events and keep the last ones; the host is not told
 *   2  also ring UMDISP_QUEUE_FRAMEDONE at the end of Updater_DisplayLoop
 *   3  the same with a proof: at the events of um_fd_probes the picture is summed up, in WindowServer's thread and
 *      before the ring. Two equal sums say that nobody wrote into the picture in between. Takes milliseconds a frame
 * Why that event: WindowServer draws between Updater_CompositeEncode's two events, then sends
 * Display_PresentCoreDisplay and only after it gives the display's surface back to CoreDisplay, which may still write.
 * Updater_DisplayLoop ends when that call has returned, and only frames that draw have it. Updater_Overall and
 * Updater_Complete also end passes that drew nothing.
 * machdep.um.framedone: state and counters. machdep.um.framedone_log: the last UM_FD_LOG events, oldest first,
 * each a line of fixed width (tools/bench/framedone.py reads it). Times are the host's CLOCK_MONOTONIC in ns. The
 * kernel does not see the writes into the frame buffer, so there is no time of the last one; the host knows what
 * its looks found.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/kauth.h>
#include <sys/kdebug.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <os/atomic_private.h>
#include <um/hostops.h>
#include <um/dev_display.h>
#include "um_framedone.h"

extern const struct um_hostops *um_ops;

/* for the display driver (docs/drivers.md) */
bool um_framedone_attach(uint32_t dev_id, const volatile struct umdisp_shm *shm);
void um_framedone_viewer(bool on);
void um_framedone_detach(void);

static TUNABLE(uint32_t, um_framedone, "um_framedone", 0);

#define UM_FD_OVERALL     0x31d000a4u   /* Updater_Overall */
#define UM_FD_LOOP        0x31d00224u   /* Updater_DisplayLoop */
#define UM_FD_PRESENT     0x31d000a0u   /* Display_PresentCoreDisplay */
#define UM_FD_DONE        (UM_FD_LOOP | DBG_FUNC_END)
#define UM_FD_LOG         16384u        /* a frame has about 60 events */
#define UM_FD_LOG_CHUNK   64u
#define UM_FD_LINE        74u           /* bytes of a line in framedone_log, with its newline */
#define UM_FD_CODES       64u
#define UM_FD_TEXT        8192u         /* machdep.um.framedone */

static const uint32_t um_fd_probes[] = {
	UM_FD_OVERALL | DBG_FUNC_START, UM_FD_PRESENT, UM_FD_DONE, UM_FD_OVERALL | DBG_FUNC_END,
};

struct um_fd_event {
	uint64_t ns;
	uint64_t vblank_ns;     /* the last vblank before it */
	uint32_t vblank;        /* its number */
	uint32_t id;
	uint32_t tid;
	uint32_t pid;
	uint32_t sum;           /* of the picture; 0: not taken */
};

struct um_fd_code {
	uint32_t id;
	uint32_t now, last;     /* in second `sec`, and in the one before */
	uint64_t sec;
	uint64_t total;
};

static LCK_GRP_DECLARE(um_fd_grp, "um_framedone");
static LCK_SPIN_DECLARE(um_fd_lock, &um_fd_grp);        /* the events and the counters */
static LCK_MTX_DECLARE(um_fd_arm_lock, &um_fd_grp);     /* arming and disarming */

static struct um_fd_event *um_fd_log;
static uint64_t um_fd_events;                           /* all so far: the next one goes to slot % UM_FD_LOG */
static struct um_fd_code um_fd_code[UM_FD_CODES];
static uint64_t um_fd_code_full;                        /* events of a code without a slot above */
static const volatile struct umdisp_shm *um_fd_shm;
static uint32_t um_fd_dev;
static _Atomic uint64_t um_fd_frames, um_fd_rings;      /* UM_FD_DONE events; those the host was told of */

static thread_call_t um_fd_call;
static _Atomic bool um_fd_viewer;                       /* what the driver said last */
/* written under um_fd_arm_lock */
static _Atomic bool um_fd_armed;                        /* the watch was started and not stopped by us */
static _Atomic bool um_fd_taken;                        /* a trace session has kdebug: off until the next viewer */
static uint64_t um_fd_arms, um_fd_lost;

/* the watch follows the viewer */
static void
um_fd_follow(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	lck_mtx_lock(&um_fd_arm_lock);
	const bool on = os_atomic_load(&um_fd_viewer, acquire);
	bool armed = os_atomic_load(&um_fd_armed, relaxed), taken = on && os_atomic_load(&um_fd_taken, relaxed);

	if (armed && on && !um_kdebug_watching(NULL, NULL)) {
		armed = false;
		taken = true;
		um_fd_lost++;
		printf("xnu-um: frame done: a trace session uses kdebug, off until the next viewer\n");
	} else if (armed && !on) {
		(void)um_kdebug_watch(false);
		armed = false;
	} else if (on && !armed && !taken) {
		if (um_kdebug_watch(true) == 0) {
			armed = true;
			um_fd_arms++;
		} else {
			taken = true;
			um_fd_lost++;
			printf("xnu-um: frame done: a trace session uses kdebug already, off until the next viewer\n");
		}
	}
	os_atomic_store(&um_fd_armed, armed, relaxed);
	os_atomic_store(&um_fd_taken, taken, relaxed);
	lck_mtx_unlock(&um_fd_arm_lock);
}

/* shm: the display's shared memory, valid until the detach */
bool
um_framedone_attach(uint32_t dev_id, const volatile struct umdisp_shm *shm)
{
	if (um_framedone == 0 || shm->magic != UMDISP_MAGIC) {
		return false;
	}
	if (um_fd_call == NULL) {       /* the first attach; both stay */
		um_fd_log = kalloc_data(UM_FD_LOG * sizeof(*um_fd_log), Z_WAITOK | Z_ZERO);
		um_fd_call = thread_call_allocate_with_options(um_fd_follow, NULL, THREAD_CALL_PRIORITY_KERNEL,
		    THREAD_CALL_OPTIONS_ONCE);
	}
	if (um_fd_log == NULL || um_fd_call == NULL) {
		return false;
	}
	lck_spin_lock(&um_fd_lock);
	um_fd_dev = dev_id;
	um_fd_shm = shm;
	lck_spin_unlock(&um_fd_lock);
	printf("xnu-um: frame done: um_framedone=%u, on while somebody looks at the display\n", um_framedone);
	return true;
}

/* from the driver's work loop, with each interrupt of the display */
void
um_framedone_viewer(bool on)
{
	const bool was = os_atomic_xchg(&um_fd_viewer, on, acq_rel);

	if (was != on || (on && os_atomic_load(&um_fd_armed, relaxed) && !um_kdebug_watching(NULL, NULL))) {
		thread_call_enter(um_fd_call);
	}
}

void
um_framedone_detach(void)
{
	os_atomic_store(&um_fd_viewer, false, release);
	um_fd_follow(NULL, NULL);
	lck_spin_lock(&um_fd_lock);
	um_fd_shm = NULL;
	lck_spin_unlock(&um_fd_lock);
}

/* um_fd_lock */
static void
um_fd_count(uint32_t id, uint64_t sec)
{
	for (uint32_t i = 0; i < UM_FD_CODES; i++) {
		struct um_fd_code *c = &um_fd_code[i];

		if (c->total != 0 && c->id != id) {
			continue;
		}
		if (c->sec != sec) {
			c->last = c->sec + 1 == sec ? c->now : 0;
			c->now = 0;
			c->sec = sec;
		}
		c->id = id;
		c->now++;
		c->total++;
		return;
	}
	um_fd_code_full++;
}

/* the picture that the guest writes in place, all of it; 0 when the display shows something else. Takes milliseconds */
static uint32_t
um_fd_sum(const volatile struct umdisp_shm *shm)
{
	const volatile struct umdisp_plane *p = &shm->planes[UMDISP_PLANE_PRIMARY];
	const uint64_t size = (uint64_t)p->stride * p->height;
	uint64_t h = 1;

	if (p->src_kind != UMDISP_SRC_FB || p->src != 0 || size == 0 || size > shm->fb_size) {
		return 0;
	}
	const volatile uint64_t *w = (const volatile uint64_t *)((uintptr_t)shm + shm->fb_offset);
	for (uint64_t i = 0; i < size / sizeof(*w); i++) {
		h = (h ^ w[i]) * 0x9e3779b97f4a7c15ull;
		h ^= h >> 29;
	}
	return (uint32_t)(h >> 32) | 1u;
}

static bool
um_fd_probe(uint32_t id)
{
	for (uint32_t i = 0; i < sizeof(um_fd_probes) / sizeof(um_fd_probes[0]); i++) {
		if (um_fd_probes[i] == id) {
			return true;
		}
	}
	return false;
}

void
um_framedone_event(uint32_t id)
{
	const uint32_t tid = (uint32_t)thread_tid(current_thread()), pid = (uint32_t)proc_selfpid();
	const uint64_t ns = um_ops->now_ns();
	uint32_t sum = 0;

	if (um_framedone == 3 && um_fd_probe(id)) {
		/* the display's memory stays mapped: only the driver's stop, which never comes while the display is open,
		   ends the attach */
		const volatile struct umdisp_shm *s = um_fd_shm;

		if (s != NULL) {
			sum = um_fd_sum(s);
		}
	}

	lck_spin_lock(&um_fd_lock);
	const volatile struct umdisp_shm *shm = um_fd_shm;
	const uint32_t dev = um_fd_dev;
	if (shm != NULL) {
		um_fd_log[um_fd_events++ % UM_FD_LOG] = (struct um_fd_event){
			.ns = ns, .vblank_ns = shm->vblank_ns, .vblank = (uint32_t)shm->vblank_count, .id = id, .tid = tid,
			.pid = pid, .sum = sum,
		};
		um_fd_count(id, ns / NSEC_PER_SEC);
	}
	lck_spin_unlock(&um_fd_lock);
	if (id == UM_FD_DONE && shm != NULL) {
		os_atomic_inc(&um_fd_frames, relaxed);
		if (um_framedone >= 2 && os_atomic_load(&um_fd_viewer, relaxed)) {
			os_atomic_inc(&um_fd_rings, relaxed);
			um_ops->dev_notify(dev, UMDISP_QUEUE_FRAMEDONE);
		}
	}
}

SYSCTL_DECL(_machdep_um);

static int
um_sysctl_framedone SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct um_fd_code c[UM_FD_CODES];
	uint64_t maps, strays;

	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	char *buf = kalloc_data(UM_FD_TEXT, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	const bool watching = um_kdebug_watching(&maps, &strays);
	const uint64_t sec = um_ops->now_ns() / NSEC_PER_SEC;
	lck_spin_lock(&um_fd_lock);
	memcpy(c, um_fd_code, sizeof(c));
	const uint64_t events = um_fd_events, full = um_fd_code_full;
	lck_spin_unlock(&um_fd_lock);
	int n = scnprintf(buf, UM_FD_TEXT,
	    "mode %u viewer %d watching %d arms %llu lost %llu maps %llu strays %llu "
	    "events %llu frames %llu rings %llu uncounted %llu\n",
	    um_framedone, os_atomic_load(&um_fd_viewer, relaxed), watching, um_fd_arms, um_fd_lost, maps, strays, events,
	    os_atomic_load(&um_fd_frames, relaxed), os_atomic_load(&um_fd_rings, relaxed), full);
	for (uint32_t i = 0; i < UM_FD_CODES && c[i].total != 0; i++) {
		/* the last whole second */
		const uint32_t per = c[i].sec == sec ? c[i].last : c[i].sec + 1 == sec ? c[i].now : 0;

		n += scnprintf(buf + n, UM_FD_TEXT - (size_t)n, "%08x last_second %u total %llu\n", c[i].id, per, c[i].total);
	}
	const int error = SYSCTL_OUT(req, buf, (size_t)n + 1);
	kfree_data(buf, UM_FD_TEXT);
	return error;
}
SYSCTL_PROC(_machdep_um, OID_AUTO, framedone, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, um_sysctl_framedone,
    "A", "um_framedone.c: state, and WindowServer's frame events by code");

static int
um_sysctl_framedone_log SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct um_fd_event e[UM_FD_LOG_CHUNK];
	const size_t size = UM_FD_LOG_CHUNK * UM_FD_LINE + 1;
	int error = 0;

	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (um_fd_log == NULL) {
		return SYSCTL_OUT(req, "", 1);
	}
	char *buf = kalloc_data(size, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	lck_spin_lock(&um_fd_lock);
	const uint64_t end = um_fd_events;
	lck_spin_unlock(&um_fd_lock);
	/* always UM_FD_LOG lines: the size must not change between the two calls of a reader. id 0: no event, or one that
	   was overwritten meanwhile */
	for (uint32_t i = 0; i < UM_FD_LOG && error == 0; i += UM_FD_LOG_CHUNK) {
		int n = 0;

		lck_spin_lock(&um_fd_lock);
		for (uint32_t k = 0; k < UM_FD_LOG_CHUNK; k++) {
			const uint64_t at = end + i + k;        /* event number + UM_FD_LOG */

			if (at < UM_FD_LOG || at < um_fd_events) {
				e[k] = (struct um_fd_event){ 0 };
			} else {
				e[k] = um_fd_log[at % UM_FD_LOG];
			}
		}
		lck_spin_unlock(&um_fd_lock);
		for (uint32_t k = 0; k < UM_FD_LOG_CHUNK; k++) {
			n += scnprintf(buf + n, size - (size_t)n, "%016llx %016llx %08x %08x %06x %05x %08x\n",
			    e[k].ns, e[k].vblank_ns, e[k].vblank, e[k].id, e[k].tid & 0xffffffu, e[k].pid & 0xfffffu, e[k].sum);
		}
		error = SYSCTL_OUT(req, buf, (size_t)n);
	}
	kfree_data(buf, size);
	return error != 0 ? error : SYSCTL_OUT(req, "", 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, framedone_log, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED, 0, 0,
    um_sysctl_framedone_log, "A", "the last frame events: ns, vblank ns and number, code, thread, process, sum");
