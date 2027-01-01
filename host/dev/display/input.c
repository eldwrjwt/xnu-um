/*
 * Host input backend: single-producer event ring into guest RAM (include/um/dev_input.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "umdisplay.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct umin_dev {
	struct umdev_env env;
	struct umin_shm *shm;
	struct umin_event *ev;
	pthread_mutex_t lock;
	/* lat=1 (measurement): per ring slot, the index of the event in it, when it was pushed and when the guest took
	   it; seen: the guest's tail at the last poll. NULL: off */
	struct umin_lat { uint32_t idx; uint64_t push_ns, take_ns; } *lat;
	uint32_t lat_seen;
	uint32_t n;                      /* nevents, our own copy (the ring header is in guest memory) */
};

uint64_t umin_shm_size(uint32_t nevents)
{
	return 256 + (uint64_t)nevents * sizeof(struct umin_event);
}

int umin_create(const struct umdev_env *env, uint32_t nevents, int pointer_absolute, struct umin_dev **out)
{
	if (nevents == 0 || (nevents & (nevents - 1)) || !env->shm || env->shm_size < umin_shm_size(nevents))
		return -EINVAL;
	struct umin_dev *in = calloc(1, sizeof(*in));
	if (!in)
		return -ENOMEM;
	in->env = *env;
	in->shm = env->shm;
	memset(in->shm, 0, sizeof(*in->shm));
	in->shm->magic = UMIN_MAGIC;
	in->shm->version = UMIN_VERSION;
	in->shm->header_size = sizeof(struct umin_shm);
	in->shm->nevents = nevents;
	in->n = nevents;
	in->shm->ev_offset = 256;
	in->shm->has_keyboard = 1;
	in->shm->has_pointer = 1;
	in->shm->pointer_absolute = pointer_absolute ? 1 : 0;
	in->ev = (struct umin_event *)((uint8_t *)env->shm + 256);
	pthread_mutex_init(&in->lock, NULL);
	*out = in;
	return 0;
}

int umin_push(struct umin_dev *in, const struct umin_event *ev)
{
	struct umin_shm *s = in->shm;
	int rc = 0;
	pthread_mutex_lock(&in->lock);
	uint32_t head = s->head;
	uint32_t tail = __atomic_load_n(&s->tail, __ATOMIC_ACQUIRE);
	if (head - tail >= in->n) {
		__atomic_fetch_add(&s->dropped, 1, __ATOMIC_RELAXED);
		rc = -1;
	} else {
		in->ev[head & (in->n - 1)] = *ev;
		if (in->lat)
			in->lat[head & (in->n - 1)] = (struct umin_lat){ head, ev->time_ns, 0 };
		__atomic_store_n(&s->head, head + 1, __ATOMIC_RELEASE);
	}
	int irq = rc == 0 && __atomic_load_n(&s->irq_enabled, __ATOMIC_ACQUIRE);
	pthread_mutex_unlock(&in->lock);
	if (irq && in->env.raise_irq)
		in->env.raise_irq(in->env.ctx);
	return rc;
}

uint32_t umin_head(struct umin_dev *in)
{
	pthread_mutex_lock(&in->lock);
	uint32_t h = in->shm->head;
	pthread_mutex_unlock(&in->lock);
	return h;
}

int umin_lat_enable(struct umin_dev *in)
{
	pthread_mutex_lock(&in->lock);
	if (!in->lat) {
		in->lat = calloc(in->n, sizeof(*in->lat));
		in->lat_seen = in->shm->head;
	}
	int rc = in->lat ? 0 : -1;
	pthread_mutex_unlock(&in->lock);
	return rc;
}

/* the guest's tail is its own to write: it is read once and only events the host pushed (up to head) are marked */
void umin_lat_poll(struct umin_dev *in, uint64_t now_ns)
{
	pthread_mutex_lock(&in->lock);
	if (in->lat) {
		const uint32_t head = in->shm->head, tail = __atomic_load_n(&in->shm->tail, __ATOMIC_ACQUIRE);
		const uint32_t mask = in->n - 1;
		if (tail - in->lat_seen > head - in->lat_seen)   /* past head, or back: start again from head */
			in->lat_seen = head;
		else
			for (; in->lat_seen != tail; in->lat_seen++) {
				struct umin_lat *l = &in->lat[in->lat_seen & mask];
				if (l->idx == in->lat_seen && !l->take_ns)
					l->take_ns = now_ns;
			}
	}
	pthread_mutex_unlock(&in->lock);
}

int umin_lat_get(struct umin_dev *in, uint32_t idx, uint64_t *push_ns, uint64_t *take_ns)
{
	int rc = 0;
	pthread_mutex_lock(&in->lock);
	if (in->lat) {
		const struct umin_lat *l = &in->lat[idx & (in->n - 1)];
		if (l->idx == idx && l->push_ns) {
			*push_ns = l->push_ns;
			*take_ns = l->take_ns;
			rc = 1;
		}
	}
	pthread_mutex_unlock(&in->lock);
	return rc;
}

void umin_set_abs_range(struct umin_dev *in, uint32_t w, uint32_t h)
{
	if (!in)
		return;
	__atomic_store_n(&in->shm->abs_width, w, __ATOMIC_RELEASE);
	__atomic_store_n(&in->shm->abs_height, h, __ATOMIC_RELEASE);
}

void umin_notify(struct umin_dev *in, uint32_t queue)
{
	(void)in;
	(void)queue;   /* LED changes: nothing to do for the headless/SDL host */
}

void umin_destroy(struct umin_dev *in)
{
	if (!in)
		return;
	pthread_mutex_destroy(&in->lock);
	free(in->lat);
	free(in);
}
