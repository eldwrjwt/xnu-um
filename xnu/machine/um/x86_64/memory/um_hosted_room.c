/*
 * um_hosted_room.c - when Linux is about to run out of memory, XNU ends a program first. Part of um_hosted=1.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * Host-owned memory (um_hosted.c) comes on top of MEM, and nothing in XNU bounds it. Linux would end a program too, but
 * in the middle of the kernel if one of its threads is there, and the VM with it. So a thread here reads how much Linux
 * can still give (hostop mem_room).
 * One rule: with less than UM_HR_MARGIN left, the program that holds the most anonymous memory at the host gets
 * SIGKILL, with the reason and in the way of XNU's own memory killer. launchd and the kernel are never chosen. One at a
 * time: the next one only when the first has not given back half of what it had within UM_HR_WAIT_MS, also if there is
 * enough for a moment in between. A program with less than UM_HR_LEAST is never ended: then something else uses up the
 * memory, and the log says so, once for each shortage.
 *
 * The margin is what all CPUs can write between two looks and until the program's threads have stopped. A look comes
 * the sooner the less is left: UM_HR_RATE is more than the CPUs of a host can touch for the first time in a second. A
 * thread that is in a page fault of Linux, or runs in user mode, gets the kill as any other: the host's signal brings
 * it into the kernel, and the AST ends it there.
 */
#include <mach/mach_types.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/misc_protos.h>
#include <vm/vm_map_xnu.h>
#include <vm/pmap.h>
#include <um/hostops_b.h>
#include "um_hosted.h"

#define UM_HR_MARGIN    (384ull << 20)
#define UM_HR_LEAST     (64ull << 20)
#define UM_HR_RATE      (32ull << 30)           /* bytes in a second */
#define UM_HR_MIN_MS    4u
#define UM_HR_MAX_MS    500u
#define UM_HR_WAIT_MS   1000u

extern void *get_bsdtask_info(task_t);
extern int proc_pid(struct proc *);

static int64_t (*um_hr_op)(void);
static char um_hr_ev;
/* [0] looks, [1] longest look (ns), [2] least room seen, [3] programs ended, [4] nobody to end, [5] longest shortage
   (ms), [6] longest search for the largest program (ns), [7] least room in a shortage */
static uint64_t um_hr_st[8] = { [2] = UINT64_MAX, [7] = UINT64_MAX };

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

/* The program that holds the most, but not the one with the id last; its bytes, 0: none has UM_HR_LEAST. In the middle
   of an exec the task's id is not the process's: um_hosted_kill then finds no match, and the next look decides. */
static uint64_t
um_hr_largest(uint64_t last, int *pid, uint64_t *uid)
{
	const uint64_t t0 = mach_absolute_time();
	uint64_t best = UM_HR_LEAST - 1;
	task_t t;

	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, t, task_t, tasks) {
		if (t == kernel_task) {
			continue;
		}
		task_lock(t);                   /* its map and its process stay while it is looked at */
		struct proc *const p = t->active && t->map != VM_MAP_NULL ? get_bsdtask_info(t) : NULL;
		if (p != NULL && proc_pid(p) > 1 && get_task_uniqueid(t) != last) {
			const int64_t v = um_pmap_hosted_anon(vm_map_pmap(t->map));
			if (v > 0 && (uint64_t)v > best) {
				best = (uint64_t)v;
				*pid = proc_pid(p);
				*uid = get_task_uniqueid(t);
			}
		}
		task_unlock(t);
	}
	lck_mtx_unlock(&tasks_threads_lock);
	um_hr_st[6] = MAX(um_hr_st[6], um_hr_ns(t0));
	return best >= UM_HR_LEAST ? best : 0;
}

__attribute__((noreturn))
static void
um_hr_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint64_t t_kill = 0, t_low = 0, low = 0, size = 0, last = 0;
	bool told = false;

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
		if (room >= UM_HR_MARGIN) {
			if (t_low != 0) {
				um_hr_st[5] = MAX(um_hr_st[5], um_hr_ns(t_low) / NSEC_PER_MSEC);
			}
			t_low = 0;
			told = told && room < 2 * UM_HR_MARGIN;
			if (t_kill != 0 && (room >= low + size / 2 ||
			    um_hr_ns(t_kill) >= (uint64_t)UM_HR_WAIT_MS * NSEC_PER_MSEC)) {
				t_kill = last = 0;      /* over; if that program is still there, it may be chosen again */
			}
			const uint64_t ms = (room - UM_HR_MARGIN) / (UM_HR_RATE / 1000);
			um_hr_sleep((uint32_t)MAX(MIN(ms, UM_HR_MAX_MS), UM_HR_MIN_MS));
			continue;
		}
		t_low = t_low != 0 ? t_low : t0;
		um_hr_st[7] = MIN(um_hr_st[7], room);
		if (t_kill != 0 && um_hr_ns(t_kill) < (uint64_t)UM_HR_WAIT_MS * NSEC_PER_MSEC &&
		    room < low + size / 2) {
			low = MIN(low, room);
			um_hr_sleep(UM_HR_MIN_MS);
			continue;
		}
		int pid = 0;
		uint64_t uid = 0;
		size = um_hr_largest(last, &pid, &uid);
		if (size != 0 && um_hosted_kill(pid, uid, size, room)) {
			um_hr_st[3]++;
			last = uid;
			low = room;
			t_kill = mach_absolute_time();
			um_hr_sleep(UM_HR_MIN_MS);
		} else {
			um_hr_st[4]++;
			if (size == 0 && last == 0 && !told) {
				printf("xnu-um hosted: %llu MiB left at the host, but no program holds %llu MiB: none is ended\n",
				    room >> 20, UM_HR_LEAST >> 20);
				told = true;
			}
			last = size != 0 ? last : 0;
			um_hr_sleep(size != 0 ? UM_HR_MIN_MS : 100);
		}
	}
}

/* um_hosted_enable, once */
void
um_hosted_room_start(const struct um_slot_ops_b1 *ops)
{
	thread_t th;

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
	}
}

#if XNU_UM_TESTS
int
um_hosted_room_report(char *buf, size_t len)
{
	return scnprintf(buf, len, "looks:%llu lookmax_ns:%llu roomlow_mb:%llu ended:%llu nobody:%llu shortmax_ms:%llu "
	    "searchmax_ns:%llu shortlow_mb:%llu", um_hr_st[0], um_hr_st[1], um_hr_st[2] >> 20, um_hr_st[3], um_hr_st[4],
	    um_hr_st[5], um_hr_st[6], um_hr_st[7] != UINT64_MAX ? um_hr_st[7] >> 20 : 0);
}
#endif
