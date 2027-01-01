/*
 * xnu-um host runtime: device registry skeleton behind dev_open / dev_notify / dev_close.
 * Backends register with um_dev_register() from their UM_HOST_MODULE install function; the
 * runtime assigns dev ids, irq lines (UM_IRQ_DEVICE + n) and a shared window in host-reserved RAM.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "runtime_int.h"
#include "inproc.h"
#include <pthread.h>
#include <string.h>

#define MAX_BACKENDS 32
#define MAX_OPEN 62    /* irq lines 2..63 */

static struct um_dev_backend g_be[MAX_BACKENDS];
static unsigned g_nbe;
static struct { int used, reserved; unsigned be; struct um_dev_info info; } g_open[MAX_OPEN];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

int um_dev_register(const struct um_dev_backend *be)
{
	pthread_mutex_lock(&g_lock);
	if (g_nbe >= MAX_BACKENDS || !be || !be->name) {
		pthread_mutex_unlock(&g_lock);
		return -1;
	}
	g_be[g_nbe++] = *be;
	pthread_mutex_unlock(&g_lock);
	return 0;
}

/* bytes of host-reserved RAM the registered backends need for one open each. A backend whose shm goes to the
   GPU window's host part counts only if it would not fit there (dev_open then falls back to RAM). */
uint64_t um_dev_shm_need(void)
{
	uint64_t need = 0, gpu_room = 0, gpa, gsz, kpa, ksz;
	int gfd;
	if (um_gpu_window(&gpa, &gsz, &gfd)) {
		um_gpu_kernel_window(&kpa, &ksz);
		gpu_room = gsz > ksz ? gsz - ksz : 0;
	}
	pthread_mutex_lock(&g_lock);
	for (unsigned b = 0; b < g_nbe; b++) {
		const uint64_t s = (g_be[b].shm_size + 0x3fffull) & ~0x3fffull;
		if (!s)
			continue;
		if (g_be[b].shm_where == UM_DEV_SHM_GPU && s <= gpu_room) {
			gpu_room -= s;
			continue;
		}
		need += s;
	}
	pthread_mutex_unlock(&g_lock);
	return need;
}

static int64_t op_dev_open(const char *name, struct um_dev_info *info)
{
	if (um_ip_on)
		um_ip_guest_op(0);   /* counts only */
	if (!name || !info)
		return -UM_DARWIN_EINVAL;
	pthread_mutex_lock(&g_lock);
	unsigned b;
	for (b = 0; b < g_nbe; b++)
		if (!strcmp(g_be[b].name, name))
			break;
	if (b == g_nbe) {
		pthread_mutex_unlock(&g_lock);
		return -6; /* ENXIO */
	}
	unsigned id;
	for (id = 0; id < MAX_OPEN && g_open[id].used; id++)
		;
	if (id == MAX_OPEN) {
		pthread_mutex_unlock(&g_lock);
		return -24; /* EMFILE */
	}
	memset(info, 0, sizeof(*info));
	info->dev_id = id;
	info->irq_line = UM_IRQ_DEVICE + id;
	info->nqueues = g_be[b].nqueues;
	info->type = g_be[b].type;
	strncpy(info->model, g_be[b].name, sizeof(info->model) - 1);
	if (g_be[b].shm_size) {
		info->shm_size = g_be[b].shm_size;
		info->shm_pa = 0;
		if (g_be[b].shm_where == UM_DEV_SHM_GPU) { /* in the GPU window */
			info->shm_pa = um_gpu_host_alloc(g_be[b].shm_size, 0x4000);
			if (!info->shm_pa)
				um_log("%s: no room in the GPU window's host part (XNU_UM_GPU_HOST_MB); shm in guest RAM", name);
		}
		if (!info->shm_pa)
			info->shm_pa = um_phys_host_alloc(g_be[b].shm_size, 0x4000);
		if (!info->shm_pa) {
			pthread_mutex_unlock(&g_lock);
			return -UM_DARWIN_ENOMEM;
		}
	}
	g_open[id].used = 1;
	g_open[id].be = b;
	pthread_mutex_unlock(&g_lock);
	int64_t r = g_be[b].open ? g_be[b].open(g_be[b].ctx, info) : 0;
	if (r < 0) {
		g_open[id].used = 0;
		return r;
	}
	g_open[id].info = *info;
	return 0;
}

/* Takes the highest free id for a line no dev_open hands out (the PCI slot's irq line). Its dev_notify and
   dev_close do nothing (EBADF). UM_IRQ_DEVICE + id, or 0 if every id is in use. */
uint32_t um_dev_reserve_line(void)
{
	uint32_t line = 0;
	pthread_mutex_lock(&g_lock);
	for (unsigned id = MAX_OPEN; id-- > 0;)
		if (!g_open[id].used) {
			g_open[id].used = 1;
			g_open[id].reserved = 1;
			line = UM_IRQ_DEVICE + id;
			break;
		}
	pthread_mutex_unlock(&g_lock);
	return line;
}

static void op_dev_notify(uint32_t id, uint32_t q)
{
	if (id < MAX_OPEN && g_open[id].used && !g_open[id].reserved && g_be[g_open[id].be].notify)
		g_be[g_open[id].be].notify(g_be[g_open[id].be].ctx, q);
}

static int64_t op_dev_close(uint32_t id)
{
	if (um_ip_on)
		um_ip_guest_op(1);   /* counts only */
	if (id >= MAX_OPEN || !g_open[id].used || g_open[id].reserved)
		return -9; /* EBADF */
	int64_t r = g_be[g_open[id].be].close ? g_be[g_open[id].be].close(g_be[g_open[id].be].ctx) : 0;
	g_open[id].used = 0; /* shm window is not recycled (bump allocator) */
	return r;
}

/* the picture memory (include/um/picture.h): set once by the PCI slot at install, read by display0 at its open */
static struct { int fd; void *map; uint64_t size; } g_pic = { -1, NULL, 0 };
static int g_pic_state;   /* 0 unset, 1 being set, 2 set */

int um_picture_set(int fd, void *map, uint64_t size)
{
	int z = 0;
	if (fd < 0 || !map || !size || !__atomic_compare_exchange_n(&g_pic_state, &z, 1, 0, __ATOMIC_ACQ_REL,
	    __ATOMIC_ACQUIRE))
		return -1;
	g_pic.fd = fd;
	g_pic.map = map;
	g_pic.size = size;
	__atomic_store_n(&g_pic_state, 2, __ATOMIC_RELEASE);
	return 0;
}

int um_picture_get(int *fd, void **map, uint64_t *size)
{
	if (__atomic_load_n(&g_pic_state, __ATOMIC_ACQUIRE) != 2)
		return -1;
	*fd = g_pic.fd;
	*map = g_pic.map;
	*size = g_pic.size;
	return 0;
}

void um_dev_irq(uint32_t id)
{
	if (id < MAX_OPEN)
		um_irq_raise(0, UM_IRQ_DEVICE + id);
}

void um_dev_fill_ops(struct um_hostops *ops)
{
	ops->dev_open = op_dev_open;
	ops->dev_notify = op_dev_notify;
	ops->dev_close = op_dev_close;
}
