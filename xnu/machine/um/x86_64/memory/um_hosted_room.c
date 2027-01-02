/*
 * um_hosted_room.c - when Linux is about to run out of memory, XNU ends a program first. Part of um_hosted=1.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * Host-owned memory (um_hosted.c) comes on top of MEM, and nothing in XNU bounds it. Linux would end a program too, but
 * in the middle of the kernel if one of its threads is there, and the VM with it. So a thread here reads how much Linux
 * can still give (hostop mem_room).
 * One rule: with less than UM_HR_MARGIN left, the program that holds the most memory at the host, private and shared,
 * is ended, with the reason and in the way of XNU's own memory killer. launchd and the kernel are never chosen. Then
 * its memory is waited for, until half of it is back or for UM_HR_WAIT_MS, and nobody else is ended while the room
 * does not get smaller. If it does, somebody takes memory faster than it comes back: the next one is the program that
 * has grown the most since the last one was ended, so a large program that takes nothing stays. From then on the
 * memory of both is waited for. A program with less than UM_HR_LEAST, or that has grown by less, is never ended: then
 * something else uses up the memory, and the log says so, once for each shortage. If half is not back after
 * UM_HR_WAIT_MS, one that was ended may be chosen once more: a program in the middle of an exec gets a SIGKILL, and
 * XNU drops even that when no thread can take it at that moment.
 * Before that, free memory of XNU whose host copies are still there goes back: at every look in a shortage at which at
 * least UM_HR_BACK_PAGES free pages still have their host copy (um_freerep_there, once the sweeper has done its first
 * sweep), an urgent sweep is asked for (um_freerep_urgent) and nobody is ended, unless less than a quarter of the
 * margin is left and the room did not grow since the last look. So a program is not ended for memory that XNU itself
 * holds free, one that takes memory faster than it comes back is still ended before Linux runs out, and with nothing
 * to give back the ending comes as before, without a sweep.
 *
 * With um_room=1 XNU acts earlier too, in steps that only depend on the room (um/roomstep.h): first its page-out thread
 * drops unused pages of files, in passes of at most UM_RS_PASS, and um_freerep gives the free pages to Linux after each
 * pass. With less room macOS sees a memory warning, then a critical one (vm_pressure_response), and does what it does
 * on a Mac. With room enough a look costs one comparison more.
 *
 * The margin is what all CPUs can write between two looks and until the program's threads have stopped. A look comes
 * the sooner the less is left: UM_HR_RATE is more than the CPUs of a host can touch for the first time in a second. The
 * threads are stopped all at once from outside (um_hosted_end_proc): one that runs, also in a page fault of Linux, gets the
 * host's signal, and one that waits for a CPU sees it before its next instruction.
 */
#include <mach/mach_types.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <kern/startup.h>
#include <kern/misc_protos.h>
#include <vm/vm_map_xnu.h>
#include <vm/pmap.h>
#include <vm/vm_page.h>
#include <vm/vm_pageout_xnu.h>
#include <um/hostops_b.h>
#include <um/roomstep.h>
#include "um_hosted.h"
#include "um_shm.h"

#define UM_HR_MARGIN    (384ull << 20)
#define UM_HR_LEAST     (64ull << 20)
#define UM_HR_RATE      (32ull << 30)           /* bytes in a second */
#define UM_HR_MIN_MS    4u
#define UM_HR_LOW_MS    2u                      /* in a shortage */
#define UM_HR_MAX_MS    500u
#define UM_HR_WAIT_MS   1000u
#define UM_HR_BACK_PAGES 2048u                  /* FR_CHUNK_MAX of um_freerep.c: fewer are not worth a wait */

#define UM_RS_PASS      (256ull << 20)
#define UM_RS_PASS_MS   250u                    /* from one pass to the next: um_freerep needs about that for one */
#define UM_RS_DRY_MS    5000u                   /* after one that um_room_dry counts */
#define UM_RS_LEVEL_MS  1000u                   /* in a warning: how often XNU looks at its level again */
#define UM_RS_LINES     64u

extern void *get_bsdtask_info(task_t);
extern int proc_pid(struct proc *);

extern void vm_pressure_response(void);
extern uint32_t um_room_step_now, um_room_goal, um_room_dry, um_room_used;      /* patches/um/vm-room-steps.patch */
extern uint32_t um_freerep_active;                              /* um_freerep.c */
extern uint64_t um_freerep_sweeps;
extern int64_t um_freerep_there(void);
extern void um_freerep_now(void);
extern void um_freerep_urgent(void);

static TUNABLE(uint32_t, um_room_arg, "um_room", 0);
static struct {
	uint64_t t_pass, t_level;
	uint32_t dry, lines;
	bool pass;                              /* the page-out thread is at it */
	uint64_t passes, room;                  /* for the report */
} um_rs;

static int64_t (*um_hr_op)(void);
static char um_hr_ev;
/* [0] looks, [1] longest look (ns), [2] least room seen, [3] programs ended, [4] nobody to end, [5] longest shortage
   (ms), [6] longest search for the largest program (ns), [7] least room in a shortage, [8] looks that waited for the
   give-back of free memory instead of ending a program */
static uint64_t um_hr_st[9] = { [2] = UINT64_MAX, [7] = UINT64_MAX };

static uint64_t
um_hr_ns(uint64_t t0)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	return ns;
}

static void
um_hr_sleep(uint32_t ms)
{
	assert_wait_timeout((event_t)&um_hr_ev, THREAD_UNINT, ms, NSEC_PER_MSEC);
	(void)thread_block(THREAD_CONTINUE_NULL);
}

static bool
um_rs_over(uint64_t t, uint32_t ms)
{
	return t == 0 || um_hr_ns(t) >= (uint64_t)ms * NSEC_PER_MSEC;
}

/* before the last resort: what has to happen with this much room? Only um_hr_thread */
static void
um_rs_look(uint64_t room)
{
	static const char *const what[UM_ROOM_STEPS] = { "enough again", "unused pages of files are dropped",
	    "macOS gets a memory warning", "macOS gets the critical memory warning" };
	const uint32_t was = um_room_step_now, s = um_room_step(was, room);

	um_rs.room = room;
	if (__probable(s == UM_ROOM_PLENTY && was == UM_ROOM_PLENTY && !um_rs.pass)) {
		return;
	}
	if (s != was) {
		os_atomic_store(&um_room_step_now, s, relaxed);
		if (um_rs.lines < UM_RS_LINES) {
			um_rs.lines++;
			printf("xnu-um hosted: %llu MiB left at the host: %s\n", room >> 20, what[s]);
		}
	}
	if (s == UM_ROOM_PLENTY) {
		os_atomic_store(&um_room_goal, 0, relaxed);
		um_room_used = 0;               /* the next shortage starts with a fast round again */
	}
	if (um_rs.pass && os_atomic_load(&um_room_goal, relaxed) == 0) {
		um_rs.pass = false;
		um_freerep_now();
	}
	if (s != UM_ROOM_PLENTY && !um_rs.pass && um_freerep_active != 0 &&
	    um_rs_over(um_rs.t_pass, um_rs.dry != um_room_dry ? UM_RS_DRY_MS : UM_RS_PASS_MS)) {
		const uint64_t want = um_room_mark[UM_ROOM_FILES][1] - MIN(room, um_room_mark[UM_ROOM_FILES][1] - PAGE_SIZE);

		um_rs.dry = um_room_dry;
		um_rs.t_pass = mach_absolute_time();
		um_rs.pass = true;
		um_rs.passes++;
		os_atomic_store(&um_room_goal, MAX(vm_page_free_count, vm_page_free_target) +
		    (uint32_t)atop_64(MIN(want, UM_RS_PASS)), relaxed);
	}
	if (um_rs.pass) {                       /* again at each look: a wake-up just before it goes to sleep is lost */
		thread_wakeup((event_t)&vm_page_free_wanted);
	}
	/* stock looks at the level only when its own count of pages changes */
	if (MAX(s, was) >= UM_ROOM_WARNING && (s != was || um_rs_over(um_rs.t_level, UM_RS_LEVEL_MS))) {
		um_rs.t_level = mach_absolute_time();
		vm_pressure_response();
	}
}

#define UM_HR_ENDED     UINT64_MAX      /* um_pmap_hosted_seen: it has been ended, its memory comes back */

struct um_hr_pick {
	uint64_t uid, size;                     /* size: what it holds; 0: no program was found */
	int pid;
};

/* Looks at every program but launchd. ended == NULL: finds the one that holds the most, or with grown the one that has
   grown the most since the last one was ended; with again also among those that have been ended. Else ended has just
   been ended: marks it, and keeps for all others what they hold now. In the middle of an exec the task's id is not the
   process's: um_hosted_find then finds no match, and the next look decides. skip: this program is being ended, and its
   task may be locked until all of its threads have stopped; the same goes for one that is not active any more. */
static struct um_hr_pick
um_hr_walk(bool grown, bool again, uint64_t skip, const struct um_hr_pick *ended)
{
	const uint64_t t0 = mach_absolute_time();
	struct um_hr_pick r = { 0 };
	uint64_t best = UM_HR_LEAST - 1;
	struct um_tasks ts;

	um_tasks_take(&ts, "um_hr_walk");
	for (uint32_t i = 0; i < ts.n; i++) {
		const task_t t = ts.t[i];
		if (!t->active || get_task_uniqueid(t) == skip) {
			continue;
		}
		task_lock(t);                   /* its map and its process stay while it is looked at */
		struct proc *const p = t->active && t->map != VM_MAP_NULL ? get_bsdtask_info(t) : NULL;
		if (p != NULL && proc_pid(p) > 1) {
			const pmap_t pm = vm_map_pmap(t->map);
			uint64_t *const seen = um_pmap_hosted_seen(pm);
			const int64_t a = um_pmap_hosted_anon(pm);
			const uint64_t v = (a > 0 ? (uint64_t)a : 0) + um_shm_held(pm), uid = get_task_uniqueid(t);
			if (*seen == UM_HR_ENDED && !again) {
				/* nothing more to do with it */
			} else if (ended != NULL) {
				*seen = uid == ended->uid ? UM_HR_ENDED : v;
			} else {
				const uint64_t n = !grown ? v : v > *seen ? v - *seen : 0;
				if (n > best) {
					best = n;
					r = (struct um_hr_pick){ .uid = uid, .size = v, .pid = proc_pid(p) };
				}
			}
		}
		task_unlock(t);
	}
	um_tasks_put(&ts);
	um_hr_st[6] = MAX(um_hr_st[6], um_hr_ns(t0));
	return r;
}

/* A program with more pieces of host-owned memory than um_nr_many (um_pmap.c) is near Linux's limit of mappings, and
   these can not be given back: ends it, before this kernel finds no room for its own mappings in that process */
static thread_call_data_t um_hm_tc;

static void
um_hm_end(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	for (;;) {
		uint64_t uid = 0;
		uint32_t n = 0;
		int pid = 0;
		struct um_tasks ts;

		um_tasks_take(&ts, "um_hm_end");
		for (uint32_t i = 0; i < ts.n; i++) {
			const task_t t = ts.t[i];
			if (!t->active) {
				continue;
			}
			task_lock(t);
			struct proc *const p = t->active && t->map != VM_MAP_NULL ? get_bsdtask_info(t) : NULL;
			if (p != NULL && proc_pid(p) > 1 && um_pmap_hosted_many(vm_map_pmap(t->map), &n)) {
				uid = get_task_uniqueid(t);
				pid = proc_pid(p);
			}
			task_unlock(t);
			if (uid != 0) {
				break;
			}
		}
		um_tasks_put(&ts);
		void *const p = uid != 0 ? um_hosted_find(pid, uid) : NULL;
		if (p != NULL) {
			um_hosted_end_pieces(p, n);
		} else if (uid == 0) {
			break;
		}
	}
}

void
um_hosted_many(void)
{
	(void)thread_call_enter(&um_hm_tc);
}

__attribute__((noreturn))
static void
um_hr_thread(__unused void *arg, __unused wait_result_t wr)
{
	/* the last ending, 0: no memory is waited for any more; the room then, and how much is on its way back: what that
	   program held, and what those before it held if they were still waited for */
	uint64_t t_kill = 0, at = 0, size = 0, last = 0;
	uint64_t t_low = 0;
	bool told = false, again = false;       /* again: the last wait ended without half of the memory */
	uint64_t b_room = 0;                    /* the room at the last look in this shortage, 0: none yet */

	for (;;) {
		const uint64_t t0 = mach_absolute_time();
		const int64_t v = um_hr_op();
		um_hr_st[0]++;
		um_hr_st[1] = MAX(um_hr_st[1], um_hr_ns(t0));
		if (v < 0) {
			um_hr_sleep(UM_HR_MAX_MS);
			continue;
		}
		const uint64_t room = (uint64_t)v;
		um_hr_st[2] = MIN(um_hr_st[2], room);
		if (um_room_arg != 0) {
			um_rs_look(room);
		}
		if (t_kill != 0 && (room >= at + size / 2 ||
		    um_hr_ns(t_kill) >= (uint64_t)UM_HR_WAIT_MS * NSEC_PER_MSEC)) {
			t_kill = 0;
			again = room < at + size / 2;
		}
		if (room >= UM_HR_MARGIN) {
			if (t_low != 0) {
				um_hr_st[5] = MAX(um_hr_st[5], um_hr_ns(t_low) / NSEC_PER_MSEC);
			}
			t_low = 0;
			b_room = 0;
			told = told && room < 2 * UM_HR_MARGIN;
			const uint64_t ms = (room - UM_HR_MARGIN) / (UM_HR_RATE / 1000);
			um_hr_sleep((uint32_t)MAX(MIN(ms, UM_HR_MAX_MS), UM_HR_MIN_MS));
			continue;
		}
		t_low = t_low != 0 ? t_low : t0;
		um_hr_st[7] = MIN(um_hr_st[7], room);
		const uint64_t was = b_room;
		b_room = room;
		if (t_kill != 0 && room >= at) {
			um_hr_sleep(UM_HR_LOW_MS);
			continue;
		}
		if (um_freerep_active != 0 && os_atomic_load(&um_freerep_sweeps, relaxed) != 0 &&
		    um_freerep_there() >= (int64_t)UM_HR_BACK_PAGES) {
			um_freerep_urgent();
			if (!(room < UM_HR_MARGIN / 4 && room <= was)) {
				um_hr_st[8]++;
				um_hr_sleep(UM_HR_LOW_MS);
				continue;
			}
		}
		const struct um_hr_pick n = um_hr_walk(t_kill != 0, t_kill == 0 && again, t_kill != 0 ? last : 0, NULL);
		void *const p = n.size != 0 ? um_hosted_find(n.pid, n.uid) : NULL;
		if (p != NULL) {
			(void)um_hr_walk(false, false, last, &n);       /* first: then its task is still free */
			um_hosted_end_proc(p, n.size, room);
			last = n.uid;
			um_hr_st[3]++;
			/* some of the earlier memory may be back already: then the wait is only longer */
			size = n.size + (t_kill != 0 ? size : 0);
			at = room;
			t_kill = mach_absolute_time();
		} else if (n.size == 0 && t_kill == 0) {
			um_hr_st[4]++;
			if (!told) {
				printf("xnu-um hosted: %llu MiB left at the host, but no program holds %llu MiB: none is ended\n",
				    room >> 20, UM_HR_LEAST >> 20);
				told = true;
			}
			um_hr_sleep(100);
			continue;
		}
		um_hr_sleep(UM_HR_LOW_MS);
	}
}

/* um_hosted_enable, once */
void
um_hosted_room_start(const struct um_slot_ops_b1 *ops)
{
	thread_t th;

	thread_call_setup_with_options(&um_hm_tc, um_hm_end, NULL, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	const uint64_t lim = UM_SLOT_OPS_HAS(ops, map_limit) ? ops->map_limit() : 65530;
	um_nr_many = (uint32_t)MIN(lim / 4 * 3, 1u << 20);
	if (!UM_SLOT_OPS_HAS(ops, mem_room) || um_hosted_anon_op == NULL) {
		printf("xnu-um hosted: the host has no mem_room: when memory runs out Linux ends the VM\n");
		return;
	}
	um_hr_op = ops->mem_room;
	if (kernel_thread_start_priority(um_hr_thread, NULL, MAXPRI_KERNEL, &th) == KERN_SUCCESS) {
		thread_set_thread_name(th, "um_hosted_room");
		thread_deallocate(th);
		printf("xnu-um hosted: with less than %llu MiB left at the host the largest program is ended\n",
		    UM_HR_MARGIN >> 20);
		if (um_room_arg != 0) {
			printf("xnu-um hosted: unused file pages go below %llu MiB, memory warnings below %llu and %llu\n",
			    um_room_mark[UM_ROOM_FILES][0] >> 20, um_room_mark[UM_ROOM_WARNING][0] >> 20,
			    um_room_mark[UM_ROOM_CRITICAL][0] >> 20);
		}
	}
}

#if XNU_UM_TESTS
int
um_hosted_room_report(char *buf, size_t len)
{
	return scnprintf(buf, len, "looks:%llu lookmax_ns:%llu roomlow_mb:%llu ended:%llu nobody:%llu shortmax_ms:%llu "
	    "searchmax_ns:%llu shortlow_mb:%llu now_mb:%llu step:%u passes:%llu dry:%u dropped:%llu backwaits:%llu "
	    "backthere_mb:%lld",
	    um_hr_st[0], um_hr_st[1], um_hr_st[2] >> 20, um_hr_st[3], um_hr_st[4],
	    um_hr_st[5], um_hr_st[6], um_hr_st[7] != UINT64_MAX ? um_hr_st[7] >> 20 : 0,
	    um_rs.room >> 20, um_room_step_now, um_rs.passes, um_room_dry,
	    /* every file page the page-out thread freed since the start, whatever the reason */
	    (uint64_t)vm_pageout_vminfo.vm_pageout_freed_external + vm_pageout_vminfo.vm_pageout_freed_speculative +
	    vm_pageout_vminfo.vm_pageout_freed_cleaned, um_hr_st[8], (long long)um_freerep_there() / 256);
}
#endif
