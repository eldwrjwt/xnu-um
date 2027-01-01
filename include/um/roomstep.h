/*
 * xnu-um: from how much memory the host can still give (hostop mem_room) to what XNU does about it. Used by the kernel
 * (um_hosted_room.c) and by host/tests/test_memroom.c.
 *
 * The room is the smaller of what is left under the container's limit and what the machine has. Each step starts below
 * its first number and ends at its second, a quarter higher, so that what a step frees does not end it at once.
 *   files      the page-out thread drops unused pages of files. Nobody notices but by reading them again, so it is
 *              first and has the most time: 1536 MiB.
 *   warning    macOS tells its programs that memory is short, and ends idle ones, one in a second: 1024 MiB. Programs
 *              need some seconds to react; 1024 to 640 MiB is that time when memory goes at about 100 MiB a second.
 *   critical   the same with the critical notice: 640 MiB, 256 MiB above the last resort.
 * The last resort below 384 MiB, where the largest program is ended, is not a step here (um_hosted_room.c).
 * The numbers are fixed: what programs take in a second does not depend on the size of the container.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_ROOMSTEP_H
#define UM_ROOMSTEP_H

enum { UM_ROOM_PLENTY, UM_ROOM_FILES, UM_ROOM_WARNING, UM_ROOM_CRITICAL, UM_ROOM_STEPS };

static const unsigned long long um_room_mark[UM_ROOM_STEPS][2] = {
	[UM_ROOM_FILES]    = { 1536ull << 20, 1920ull << 20 },
	[UM_ROOM_WARNING]  = { 1024ull << 20, 1280ull << 20 },
	[UM_ROOM_CRITICAL] = {  640ull << 20,  800ull << 20 },
};

/* the step with this much room, when it was "was" before */
static inline unsigned um_room_step(unsigned was, unsigned long long room)
{
	unsigned s = UM_ROOM_CRITICAL;

	while (s != UM_ROOM_PLENTY && room >= um_room_mark[s][was >= s])
		s--;
	return s;
}
#endif
