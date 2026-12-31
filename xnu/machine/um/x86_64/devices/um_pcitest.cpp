/*
 * xnu-um x86_64: test helpers behind machdep.um.pcitest (um_pcislot_sysctl.c) for the slot's memory BAR in fast
 * mode; test builds only (XNU_UM_TESTS=1).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: iokit
 *
 * With no kexts loaded nothing maps the slot's BARs, so the test needs these two:
 *   um_pcitest_bar0: map BAR0's first page into the kernel (cache inhibited, as a driver does) and read the magic
 *                    and the version on the calling thread: the loads fault into um_pcislot_kfault (the register path).
 *   um_pcitest_map:  map a page range of the memory BAR into a task, read-write, no X (a physical descriptor: a
 *                    device pager, so vm_fault takes its contiguous path, pmap_map_block, pmap_enter per page, and
 *                    um_pmap.c's fast-mode memory-BAR rules apply). The IOMemoryMap is kept in a table of
 *                    UM_PCITEST_MAPS; um_pcitest_release drops them all (each unmaps its range; a dead task's map
 *                    goes with it).
 */
#if XNU_UM_TESTS
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <sys/errno.h>

#define UM_PCITEST_MAPS 16

extern "C" int um_pcitest_bar0(uint64_t pa, uint32_t *magic, uint32_t *version);
extern "C" int um_pcitest_map(task_t task, uint64_t pa, uint64_t len, uint64_t *uva);
extern "C" void um_pcitest_release(void);

LCK_GRP_DECLARE(um_pcitest_grp, "um_pcitest");
LCK_MTX_DECLARE(um_pcitest_mtx, &um_pcitest_grp);
static IOMemoryMap *um_pcitest_maps[UM_PCITEST_MAPS];

int
um_pcitest_bar0(uint64_t pa, uint32_t *magic, uint32_t *version)
{
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)pa, PAGE_SIZE, kIODirectionInOut);
	if (md == NULL) {
		return ENOMEM;
	}
	IOMemoryMap *m = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
	md->release();          /* the map holds its own reference */
	if (m == NULL) {
		return EIO;
	}
	volatile const uint32_t *r = (volatile const uint32_t *)m->getAddress();
	*magic = r[0];
	*version = r[1];
	m->release();           /* unmaps */
	return 0;
}

int
um_pcitest_map(task_t task, uint64_t pa, uint64_t len, uint64_t *uva)
{
	int err = ENOSPC;

	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)pa, (IOByteCount)len,
	    kIODirectionInOut);
	if (md == NULL) {
		return ENOMEM;
	}
	lck_mtx_lock(&um_pcitest_mtx);
	for (uint32_t i = 0; i < UM_PCITEST_MAPS; i++) {
		if (um_pcitest_maps[i] != NULL) {
			continue;
		}
		IOMemoryMap *m = md->createMappingInTask(task, 0, kIOMapAnywhere | kIOMapCopybackCache);
		if (m == NULL) {
			err = EIO;
			break;
		}
		*uva = m->getAddress();
		um_pcitest_maps[i] = m;         /* the table's reference; um_pcitest_release drops it */
		err = 0;
		break;
	}
	lck_mtx_unlock(&um_pcitest_mtx);
	md->release();                  /* a map, if made, holds its own reference */
	return err;
}

void
um_pcitest_release(void)
{
	lck_mtx_lock(&um_pcitest_mtx);
	for (uint32_t i = 0; i < UM_PCITEST_MAPS; i++) {
		if (um_pcitest_maps[i] != NULL) {
			um_pcitest_maps[i]->release();
			um_pcitest_maps[i] = NULL;
		}
	}
	lck_mtx_unlock(&um_pcitest_mtx);
}
#endif /* XNU_UM_TESTS */
