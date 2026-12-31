/*
 * vkdirect UMTL engine (see umtl_vk.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "umtl_vk_int.h"
#include "umtl_xlat.h"

static const VkBufferUsageFlags BUF_USAGE = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
	VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
	VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;

int uvki_memtype(struct uvk_dev *d, uint32_t bits, VkMemoryPropertyFlags want)
{
	for (uint32_t i = 0; i < d->mp.memoryTypeCount; i++)
		if ((bits & (1u << i)) && (d->mp.memoryTypes[i].propertyFlags & want) == want)
			return (int)i;
	return -1;
}

int uvki_alloc(struct uvk_dev *d, const VkMemoryRequirements *mr, VkMemoryPropertyFlags props, int addressable,
               VkDeviceMemory *out)
{
	int t = uvki_memtype(d, mr->memoryTypeBits, props);
	if (t < 0 && !(props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
		t = uvki_memtype(d, mr->memoryTypeBits, 0);
	if (t < 0)
		return -DE_NOMEM;
	VkMemoryAllocateFlagsInfo fi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
	                                 .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
	VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = addressable && d->bda ? &fi : NULL,
	                            .allocationSize = mr->size, .memoryTypeIndex = (uint32_t)t };
	return uvki_AllocateMemory(d, &ai, out);
}

/* h22: the device-memory budget. Keys are VkDeviceMemory handles (never 0); linear probing, backward-shift delete */
static uint32_t dm_slot(uint64_t h, uint32_t mask)
{
	h ^= h >> 33;
	h *= 0xff51afd7ed558ccdull;
	h ^= h >> 33;
	return (uint32_t)h & mask;
}

static int dm_put(struct uvk_dev *d, uint64_t h, uint64_t size)   /* dm_lk held */
{
	if ((d->ndm + 1) * 2 > d->capdm) {
		uint32_t nc = d->capdm ? d->capdm * 2 : 256;
		struct dmrec *n = calloc(nc, sizeof(*n));
		if (!n)
			return -1;
		for (uint32_t i = 0; i < d->capdm; i++) {
			if (!d->dm[i].h)
				continue;
			uint32_t j = dm_slot(d->dm[i].h, nc - 1);
			while (n[j].h)
				j = (j + 1) & (nc - 1);
			n[j] = d->dm[i];
		}
		free(d->dm);
		d->dm = n;
		d->capdm = nc;
	}
	uint32_t m = d->capdm - 1, j = dm_slot(h, m);
	while (d->dm[j].h)
		j = (j + 1) & m;
	d->dm[j].h = h;
	d->dm[j].size = size;
	d->ndm++;
	return 0;
}

static uint64_t dm_take(struct uvk_dev *d, uint64_t h)   /* dm_lk held; its size, 0 if it was not charged */
{
	if (!d->capdm)
		return 0;
	uint32_t m = d->capdm - 1, j = dm_slot(h, m);
	while (d->dm[j].h && d->dm[j].h != h)
		j = (j + 1) & m;
	if (!d->dm[j].h)
		return 0;
	uint64_t size = d->dm[j].size;
	d->dm[j].h = 0;
	d->ndm--;
	for (uint32_t i = (j + 1) & m; d->dm[i].h; i = (i + 1) & m) {
		uint32_t k = dm_slot(d->dm[i].h, m);
		if (j <= i ? (k <= j || k > i) : (k <= j && k > i)) {   /* its home is not in (j, i]: move it into the hole */
			d->dm[j] = d->dm[i];
			d->dm[i].h = 0;
			j = i;
		}
	}
	return size;
}

int uvki_AllocateMemory(struct uvk_dev *d, const VkMemoryAllocateInfo *ai, VkDeviceMemory *out)
{
	struct uvk_dev *c = d->charge ? d->charge : d;   /* h29: a private device charges the VM's budget */
	uint64_t sz = ai->allocationSize;
	*out = VK_NULL_HANDLE;
	pthread_mutex_lock(&c->dm_lk);
	if (c->dm_budget && (sz > c->dm_budget || c->dm_used > c->dm_budget - sz)) {
		uint32_t n = ++c->dm_refused;
		uint64_t used = c->dm_used, budget = c->dm_budget;
		pthread_mutex_unlock(&c->dm_lk);
		if (n <= 8 || !(n & (n - 1)))
			fprintf(stderr, "metald: device memory budget spent: %llu KiB refused (%llu of %llu MiB charged; %u refused "
			        "so far)%s\n", (unsigned long long)(sz >> 10), (unsigned long long)(used >> 20),
			        (unsigned long long)(budget >> 20), n, c != d ? " (first-draw warm-up)" : "");
		return -DE_BUDGET;
	}
	c->dm_used += sz;   /* reserved while the driver allocates */
	pthread_mutex_unlock(&c->dm_lk);
	VkResult r = vkAllocateMemory(d->dev, ai, NULL, out);
	pthread_mutex_lock(&d->dm_lk);   /* the handle -> size map is the allocating device's */
	int bad = r != VK_SUCCESS || dm_put(d, (uint64_t)(uintptr_t)*out, sz);
	pthread_mutex_unlock(&d->dm_lk);
	pthread_mutex_lock(&c->dm_lk);
	if (bad)
		c->dm_used -= sz;
	else if (c->dm_used > c->dm_peak)
		c->dm_peak = c->dm_used;
	pthread_mutex_unlock(&c->dm_lk);
	if (bad) {
		if (r == VK_SUCCESS)
			vkFreeMemory(d->dev, *out, NULL);
		*out = VK_NULL_HANDLE;
		return -DE_NOMEM;
	}
	return 0;
}

void uvki_FreeMemory(struct uvk_dev *d, VkDeviceMemory m)
{
	if (m == VK_NULL_HANDLE)
		return;
	struct uvk_dev *c = d->charge ? d->charge : d;   /* h29: fixed at the device's creation */
	pthread_mutex_lock(&d->dm_lk);
	uint64_t sz = dm_take(d, (uint64_t)(uintptr_t)m);
	pthread_mutex_unlock(&d->dm_lk);
	pthread_mutex_lock(&c->dm_lk);
	c->dm_used -= sz;
	pthread_mutex_unlock(&c->dm_lk);
	vkFreeMemory(d->dev, m, NULL);
}

void uvk_devmem_budget(struct uvk_dev *d, uint64_t bytes)
{
	pthread_mutex_lock(&d->dm_lk);
	d->dm_budget = bytes;
	pthread_mutex_unlock(&d->dm_lk);
}

void uvk_devmem_stats(struct uvk_dev *d, uint64_t *used, uint64_t *peak, uint64_t *budget, uint32_t *refused)
{
	pthread_mutex_lock(&d->dm_lk);
	*used = d->dm_used;
	*peak = d->dm_peak;
	*budget = d->dm_budget;
	*refused = d->dm_refused;
	pthread_mutex_unlock(&d->dm_lk);
}

uint64_t uvki_buffer_address(struct uvk_dev *d, VkBuffer b)
{
	if (!d->bda)
		return 0;
	VkBufferDeviceAddressInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b };
	return vkGetBufferDeviceAddress(d->dev, &bi);
}

/* ------------------------------------------------------------------ h18: queue-lock call timing */
__thread int uvki_bg;

/* P-MTLT1 (measurement only): run-queue delay of metald's threads, schedstat field 2 (ns waiting on a run queue).
   The files are opened before the sandbox (uvk_rq_open; later threads are not seen) and read with pread. Per-thread
   schedstat run delay has been unreliable on this host: logged, marked so, never acted on. */
/* P-MTLT1: at most 16 fds (RLIMIT_NOFILE is 64 and every slot holds a doorbell fd); threads made after the sandbox
   lock (lazy workers) are not sampled */
#if UMTL_RQ_SAMPLE
#define RQ_MAX 16
static int g_rq_fd[RQ_MAX], g_rq_n, g_rq_seen;

int uvk_rq_open(void)
{
	DIR *dir = opendir("/proc/self/task");
	if (!dir)
		return 0;
	struct dirent *e;
	while ((e = readdir(dir))) {
		if (e->d_name[0] < '0' || e->d_name[0] > '9')
			continue;
		g_rq_seen++;
		if (g_rq_n >= RQ_MAX)
			continue;
		char p[64];
		snprintf(p, sizeof(p), "/proc/self/task/%.20s/schedstat", e->d_name);
		int fd = open(p, O_RDONLY | O_CLOEXEC);
		if (fd >= 0)
			g_rq_fd[g_rq_n++] = fd;
	}
	closedir(dir);
	return g_rq_n;
}

int uvk_rq_threads(void) { return g_rq_seen; }

static uint64_t rq_sum(uint32_t *n)   /* ns, summed; *n threads read */
{
	uint64_t s = 0;
	*n = 0;
	for (int i = 0; i < g_rq_n; i++) {
		char b[96];
		ssize_t k = pread(g_rq_fd[i], b, sizeof(b) - 1, 0);
		if (k <= 0)
			continue;   /* the thread is gone */
		b[k] = 0;
		unsigned long long run, wait;
		if (sscanf(b, "%llu %llu", &run, &wait) == 2) {
			s += wait;
			(*n)++;
		}
	}
	return s;
}
#else   /* the default build: no run-queue sampling, no /proc/self/task files */
int uvk_rq_open(void) { return 0; }
int uvk_rq_threads(void) { return 0; }
static uint64_t rq_sum(uint32_t *n)
{
	*n = 0;
	return 0;
}
#endif

void uvki_lw_end(struct uvk_dev *d, int kind, uint64_t t0)
{
	uint64_t t1 = uvki_now_ns(), ns = t1 - t0;
	pthread_mutex_lock(&d->lw_lk);
	struct lwstat *w = &d->lw[kind + (uvki_bg ? LW_N : 0)];
	w->n++;
	w->ns += ns;
	if (ns > w->max_ns)
		w->max_ns = ns;
	if (ns >= LW_SLOW_NS) {
		w->slow++;
		if (d->nlwev < LWEV_MAX)
			d->lwev[d->nlwev++] = (struct lwev){ .kind = (uint8_t)kind, .bg = (uint8_t)(uvki_bg != 0),
			                                     .ms = (uint32_t)(ns / 1000000ull),
			                                     .inflight = __atomic_load_n(&d->npend, __ATOMIC_RELAXED),
			                                     .t_end_ns = t1 };
		else
			d->lwev_lost++;
	}
	pthread_mutex_unlock(&d->lw_lk);
}

static const char *const lw_name[LW_N] = { "vkCreateImageView", "vkDestroyImageView", "vkCreateSampler",
                                           "vkDestroyPipeline" };

int uvk_lw_event(struct uvk_dev *d, char *out, size_t cap)
{
	pthread_mutex_lock(&d->lw_lk);
	if (!d->nlwev) {
		pthread_mutex_unlock(&d->lw_lk);
		return 0;
	}
	struct lwev e = d->lwev[0];
	memmove(&d->lwev[0], &d->lwev[1], (d->nlwev - 1) * sizeof(d->lwev[0]));
	d->nlwev--;
	uint32_t lost = d->lwev_lost;
	d->lwev_lost = 0;
	pthread_mutex_unlock(&d->lw_lk);
	snprintf(out, cap, "at %llu ms (CLOCK_MONOTONIC, returned; called at %llu ms): %s took %u ms on %s (%u command "
	         "buffers in flight when it returned)%s", (unsigned long long)(e.t_end_ns / 1000000ull),
	         (unsigned long long)(e.t_end_ns / 1000000ull - e.ms), lw_name[e.kind], e.ms,
	         e.bg ? "a build thread" : "the main thread", e.inflight, lost ? "; earlier ones not logged" : "");
	return 1;
}

int uvk_lw_summary(struct uvk_dev *d, char *out, size_t cap)
{
	pthread_mutex_lock(&d->lw_lk);
	uint64_t tot = 0;
	for (int i = 0; i < 2 * LW_N; i++)
		tot += d->lw[i].n;
	if (tot == d->lw_logged) {
		pthread_mutex_unlock(&d->lw_lk);
		return 0;
	}
	d->lw_logged = tot;
	int n = 0;
	for (int i = 0; i < 2 * LW_N && n >= 0 && (size_t)n < cap; i++) {
		const struct lwstat *w = &d->lw[i];
		if (!w->n)
			continue;
		n += snprintf(out + n, cap - (size_t)n, "%s%s %s %llu calls %.0f ms, max %.1f ms, %llu >= 50 ms",
		              n ? "; " : "", i < LW_N ? "main" : "build", lw_name[i % LW_N], (unsigned long long)w->n,
		              w->ns / 1e6, w->max_ns / 1e6, (unsigned long long)w->slow);
	}
	pthread_mutex_unlock(&d->lw_lk);
	return 1;
}

/* h25: add one completed command buffer to its slot's activity (d->lk held) */
static void act_add(struct slotact *a, const struct cbprof *c, uint64_t exec_ns)
{
	uint64_t h = 1469598103934665603ull;
	uint64_t v[9] = { c->passes, c->maxw, c->maxh, c->fmt0, c->draws, c->verts, c->dispatches, c->threads, c->np };
	for (int i = 0; i < 9; i++)
		h = (h ^ v[i]) * 1099511628211ull;
	for (uint32_t i = 0; i < c->np; i++)
		h = (((h ^ c->p[i].pk) * 1099511628211ull ^ c->p[i].draws) * 1099511628211ull ^ c->p[i].px) *
		    1099511628211ull;
	a->same += a->sig_last == h;
	a->sig_last = h;
	a->cbs++;
	a->exec_ns += exec_ns;
	a->draws += c->draws;
	a->dispatches += c->dispatches;
	a->px += c->px;
	a->threads += c->threads;
	a->passes += c->passes;
	a->firsts += c->firsts;
	a->verts += c->verts;
	if ((uint64_t)c->maxw * c->maxh > (uint64_t)a->maxw * a->maxh) {
		a->maxw = c->maxw;
		a->maxh = c->maxh;
	}
	uint64_t tot = 0, totd = 0;
	for (uint32_t i = 0; i < c->np; i++) {
		tot += c->p[i].px;
		totd += c->p[i].draws;
	}
	if (!c->np) {
		a->other_exec_ns += exec_ns;   /* no draws: dispatches or blits only */
		return;
	}
	for (uint32_t i = 0; i < c->np; i++) {
		uint64_t share = tot ? (uint64_t)((double)exec_ns * c->p[i].px / tot) :
		    totd ? exec_ns * c->p[i].draws / totd : exec_ns / c->np;
		uint32_t j = 0;
		while (j < a->np && a->p[j].pk != c->p[i].pk)
			j++;
		if (j == a->np) {
			if (a->np == ACT_NP) {
				a->other_exec_ns += share;
				a->other_draws += c->p[i].draws;
				continue;
			}
			a->np++;
			memset(&a->p[j], 0, sizeof(a->p[j]));
			a->p[j].pk = c->p[i].pk;
			memcpy(a->p[j].fn, c->p[i].fn, sizeof(a->p[j].fn));
		}
		a->p[j].cbs++;
		a->p[j].draws += c->p[i].draws;
		a->p[j].px += c->p[i].px;
		a->p[j].exec_ns += share;
	}
}

int uvk_activity_take(struct uvk_slot *s, char *out, size_t cap)
{
	struct uvk_dev *d = s->d;
	struct slotact a;
	pthread_mutex_lock(&d->lk);
	a = s->act;
	memset(&s->act, 0, sizeof(s->act));
	s->act.sig_last = a.sig_last;
	pthread_mutex_unlock(&d->lk);
	if (!a.cbs)
		return 0;
	int n = snprintf(out, cap, "%llu CBs (%llu same shape as the slot's previous one), exec %.0f ms, %llu passes "
	                 "(largest %ux%u), %llu draws, %llu vertices, %.1f Mpx, %llu dispatches, %llu first uses; by exec:",
	                 (unsigned long long)a.cbs, (unsigned long long)a.same, a.exec_ns / 1e6,
	                 (unsigned long long)a.passes, a.maxw, a.maxh, (unsigned long long)a.draws,
	                 (unsigned long long)a.verts, a.px / 1e6, (unsigned long long)a.dispatches,
	                 (unsigned long long)a.firsts);
	for (int k = 0; k < 6 && n > 0 && (size_t)n < cap; k++) {
		int best = -1;
		for (uint32_t j = 0; j < a.np; j++)
			if (a.p[j].cbs && (best < 0 || a.p[j].exec_ns > a.p[best].exec_ns))
				best = (int)j;
		if (best < 0)
			break;
		n += snprintf(out + n, cap - (size_t)n, " p:%08x %s x%u in %u CBs, %.1f Mpx, %.0f ms;", a.p[best].pk,
		              a.p[best].fn, a.p[best].draws, a.p[best].cbs, a.p[best].px / 1e6, a.p[best].exec_ns / 1e6);
		a.p[best].cbs = 0;
	}
	if (n > 0 && (size_t)n < cap && (a.other_exec_ns || a.other_draws))
		snprintf(out + n, cap - (size_t)n, " rest %.0f ms (%llu draws of other pipelines, CBs without draws)",
		         a.other_exec_ns / 1e6, (unsigned long long)a.other_draws);
	return 1;
}

/* ------------------------------------------------------------------ completion thread */
static void *completer(void *arg)
{
	struct uvk_dev *d = arg;
	pthread_mutex_lock(&d->lk);
	for (;;) {
		while (!d->npend && !d->stop)
			pthread_cond_wait(&d->cv, &d->lk);
		if (!d->npend && d->stop)
			break;
		struct pending p = d->pend[d->head];
		pthread_mutex_unlock(&d->lk);
		/* P-MTLT1: the head starts running at the later of its submit and the previous completion, which is about
		   now (this thread wakes at either): the run-queue sample before it */
		uint32_t rq_n0 = 0, rq_n1 = 0;
		uint64_t rq0 = rq_sum(&rq_n0);
		VkSemaphoreWaitInfo wi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
		                           .pSemaphores = &d->tl, .pValues = &p.value };
		VkResult r;
		while ((r = vkWaitSemaphores(d->dev, &wi, 1000000000ull)) == VK_TIMEOUT)
			;
		struct umtl_stats *st = p.slot->h.st;
		uint64_t t_done = uvki_now_ns();
		uint64_t rq1 = rq_sum(&rq_n1);
		if (st) {
			__atomic_add_fetch(&st->completions, 1, __ATOMIC_RELAXED);
			__atomic_add_fetch(&st->gpu_busy_ns, t_done - p.t_submit, __ATOMIC_RELAXED);
		}
		/* h18: its own execution: from the later of its submit and the previous completion (one queue) */
		uint64_t t_start = p.t_submit > d->t_last_done ? p.t_submit : d->t_last_done;
		d->t_last_done = t_done;
		if (p.prof && t_done - t_start >= SLOW_NS) {
			pthread_mutex_lock(&d->lk);
			if (d->nslow < SLOW_MAX) {
				struct slowcb *w = &d->slow[d->nslow++];
				w->ctx = p.slot->h.ctx;
				w->exec_ns = t_done - t_start;
				w->wall_ns = t_done - p.t_submit;
				w->ahead = p.ahead;
				w->prof = *p.prof;
				w->t_done_ns = t_done;
				w->rq_ns = rq1 > rq0 ? rq1 - rq0 : 0;
				w->rq_n = rq_n0 == rq_n1 ? rq_n1 : 0;   /* a thread went away: no sum */
			} else
				d->slow_lost++;
			pthread_mutex_unlock(&d->lk);
		}
		if (p.prof) {   /* h25 */
			pthread_mutex_lock(&d->lk);
			act_add(&p.slot->act, p.prof, t_done - t_start);
			pthread_mutex_unlock(&d->lk);
		}
		if (p.prof && p.prof->jw_pk && d->jw)   /* h29: a warmed pipeline's first draw: how long it took */
			uvki_jw_real(d, p.prof, t_done - t_start);
		if (p.prof && p.prof->room_kib) {   /* h30: its first draws compiled: VmData shows them now */
			uvki_room_ran(d, p.prof, t_done - t_start);
			uvki_room_release(d, p.prof->room_kib);
		}
		free(p.prof);
		if (p.slot->h.complete)
			p.slot->h.complete(p.slot->h.ctx, p.fence_index, r == VK_SUCCESS ? p.fence_value : 0);
		pthread_mutex_lock(&d->lk);
		d->head = (d->head + 1) % d->cappend;
		__atomic_store_n(&d->npend, d->npend - 1, __ATOMIC_RELAXED);   /* lw_end reads it unlocked */
		d->processed = p.value;
		pthread_cond_broadcast(&d->cv);
		uint64_t one = 1;
		if (write(d->collect_efd, &one, 8) < 0) { /* the main loop collects later anyway */ }
	}
	pthread_mutex_unlock(&d->lk);
	return NULL;
}

/* wait until every submit <= v completed and its complete() returned */
static void wait_processed(struct uvk_dev *d, uint64_t v)
{
	pthread_mutex_lock(&d->lk);
	while (d->processed < v)
		pthread_cond_wait(&d->cv, &d->lk);
	pthread_mutex_unlock(&d->lk);
}

/* ------------------------------------------------------------------ device */
/* h29: charge: whose memory budget this device's allocations charge (NULL: its own), fixed for its life */
static int dev_create(const char *match, int validate, struct uvk_dev **out, struct uvk_info *info,
                      const char **why, struct uvk_dev *charge)
{
	*out = NULL;
	struct uvk_dev *d = calloc(1, sizeof(*d));
	if (!d)
		return -DE_NOMEM;
	d->charge = charge;
	pthread_mutex_init(&d->lw_lk, NULL);
#if UMTL_TEST_REL_WIDE   /* test builds only (umtl_vk.h) */
	const char *rw = getenv("XNU_UM_METALD_REL_WIDE");
	d->rel_wide = rw && rw[0] == '1';
#endif
	pthread_mutex_init(&d->dm_lk, NULL);
	*why = "vkCreateInstance";
	const char *layer = "VK_LAYER_KHRONOS_validation";
	VkApplicationInfo ai = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "xnu-um-metald",
	                         .apiVersion = VK_API_VERSION_1_3 };
	VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai,
	                             .enabledLayerCount = validate ? 1 : 0, .ppEnabledLayerNames = &layer };
	if (vkCreateInstance(&ici, NULL, &d->inst) != VK_SUCCESS)
		goto fail;
	uint32_t n = 0;
	vkEnumeratePhysicalDevices(d->inst, &n, NULL);
	VkPhysicalDevice pds[16];
	n = n > 16 ? 16 : n;
	vkEnumeratePhysicalDevices(d->inst, &n, pds);
	*why = "no Vulkan 1.3 device with VK_EXT_external_memory_host matches";
	VkPhysicalDeviceProperties pp;
	int has_rob2 = 0, has_line = 0, has_lr = 0, has_eds3 = 0;
	for (uint32_t i = 0; i < n && !d->phys; i++) {
		vkGetPhysicalDeviceProperties(pds[i], &pp);
		if (pp.apiVersion < VK_API_VERSION_1_3 || (match && *match && !strstr(pp.deviceName, match)))
			continue;
		uint32_t ne = 0;
		vkEnumerateDeviceExtensionProperties(pds[i], NULL, &ne, NULL);
		VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof(*ep));
		if (!ep)
			goto fail;
		vkEnumerateDeviceExtensionProperties(pds[i], NULL, &ne, ep);
		int rob2 = 0, line = 0, lr = 0, e3 = 0;
		for (uint32_t k = 0; k < ne; k++) {
			if (!strcmp(ep[k].extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME))
				d->phys = pds[i];
			if (!strcmp(ep[k].extensionName, "VK_EXT_robustness2"))
				rob2 = 1;
			if (!strcmp(ep[k].extensionName, "VK_EXT_line_rasterization"))
				line = 1;
			if (!strcmp(ep[k].extensionName, "VK_EXT_primitive_topology_list_restart"))
				lr = 1;
			if (!strcmp(ep[k].extensionName, "VK_EXT_extended_dynamic_state3"))
				e3 = 1;
		}
		free(ep);
		has_rob2 = rob2;
		has_line = line;
		has_lr = lr;
		has_eds3 = e3;
	}
	if (!d->phys)
		goto fail;
	vkGetPhysicalDeviceProperties(d->phys, &pp);
	d->lim = pp.limits;
	VkPhysicalDeviceVulkan12Properties p12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES };
	VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT, .pNext = &p12 };
	VkPhysicalDeviceProperties2 pp2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &hp };
	vkGetPhysicalDeviceProperties2(d->phys, &pp2);
	d->host_align = hp.minImportedHostPointerAlignment;
	vkGetPhysicalDeviceMemoryProperties(d->phys, &d->mp);
	uint32_t nq = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(d->phys, &nq, NULL);
	VkQueueFamilyProperties qp[16];
	nq = nq > 16 ? 16 : nq;
	vkGetPhysicalDeviceQueueFamilyProperties(d->phys, &nq, qp);
	*why = "no graphics+compute queue";
	d->qfam = UINT32_MAX;
	for (uint32_t i = 0; i < nq && d->qfam == UINT32_MAX; i++)
		if ((qp[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
		    (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
			d->qfam = i;
	if (d->qfam == UINT32_MAX)
		goto fail;
	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = d->qfam,
	                                .queueCount = 1, .pQueuePriorities = &prio };
	/* The translated SPIR-V targets metal2vulkan's runtime-floor profile (Vulkan 1.3 plus the m2v_runtime_floor
	   features): enable each floor feature the device has. Missing ones in the shader-relevant subset turn shader
	   pipelines off (shader_ok = 0, the reason in shader_why) and leave the M2 surface working. */
	VkPhysicalDeviceLineRasterizationFeaturesEXT sl = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT };
	VkPhysicalDeviceRobustness2FeaturesEXT sr = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
	                                              .pNext = has_line ? &sl : NULL };
	/* Metal restarts every indexed primitive type at the all-ones index; lists need this feature in Vulkan */
	VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT slr = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT,
		.pNext = has_rob2 ? (void *)&sr : has_line ? (void *)&sl : NULL };
	VkPhysicalDeviceVulkan13Features s13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
	                                         .pNext = has_lr ? (void *)&slr : slr.pNext };
	VkPhysicalDeviceVulkan12Features s12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &s13 };
	VkPhysicalDeviceVulkan11Features s11 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &s12 };
	VkPhysicalDeviceFeatures2 sf = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &s11 };
	/* h15: extended dynamic state 3, for the blend state Metal keeps per pipeline: with it, pipelines that differ only
	   there share one VkPipeline (umtl_vk_pso.c vshare) */
	VkPhysicalDeviceExtendedDynamicState3FeaturesEXT s3 = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT };
	if (has_eds3) {
		s3.pNext = sf.pNext;
		sf.pNext = &s3;
	}
	vkGetPhysicalDeviceFeatures2(d->phys, &sf);
	VkPhysicalDeviceLineRasterizationFeaturesEXT el = { .sType = sl.sType };
	VkPhysicalDeviceRobustness2FeaturesEXT er = { .sType = sr.sType, .pNext = has_line ? &el : NULL };
	VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT elr = { .sType = slr.sType,
		.pNext = has_rob2 ? (void *)&er : has_line ? (void *)&el : NULL };
	VkPhysicalDeviceVulkan13Features f13 = { .sType = s13.sType, .pNext = has_lr ? (void *)&elr : elr.pNext };
	VkPhysicalDeviceVulkan12Features f12 = { .sType = s12.sType, .pNext = &f13 };
	VkPhysicalDeviceVulkan11Features f11 = { .sType = s11.sType, .pNext = &f12 };
	VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11 };
	const char *miss = NULL;
	/* R: needed by translated shaders (SPIR-V capabilities, addressing); O: floor feature, enabled when present */
#define FR(dst, src, f) do { dst.f = src.f; if (!src.f && !miss) miss = #f; } while (0)
#define FO(dst, src, f) do { dst.f = src.f; } while (0)
	FO(f2.features, sf.features, robustBufferAccess);
	FR(f2.features, sf.features, shaderInt64);
	FR(f2.features, sf.features, shaderInt16);
	FR(f2.features, sf.features, fragmentStoresAndAtomics);
	FR(f2.features, sf.features, vertexPipelineStoresAndAtomics);
	FR(f2.features, sf.features, independentBlend);
	FO(f2.features, sf.features, shaderSampledImageArrayDynamicIndexing);
	FO(f2.features, sf.features, shaderStorageImageArrayDynamicIndexing);
	FO(f2.features, sf.features, shaderStorageImageWriteWithoutFormat);
	FO(f2.features, sf.features, shaderStorageImageReadWithoutFormat);   /* 0.5: read_write textures */
	FO(f2.features, sf.features, shaderStorageImageExtendedFormats);
	FO(f2.features, sf.features, samplerAnisotropy);
	FO(f2.features, sf.features, shaderImageGatherExtended);
	FO(f2.features, sf.features, logicOp);
	FO(f2.features, sf.features, fullDrawIndexUint32);
	FO(f2.features, sf.features, imageCubeArray);
	FO(f2.features, sf.features, depthBiasClamp);
	FO(f2.features, sf.features, drawIndirectFirstInstance);
	FO(f2.features, sf.features, depthClamp);
	FO(f2.features, sf.features, shaderClipDistance);
	FO(f2.features, sf.features, largePoints);
	FO(f2.features, sf.features, sampleRateShading);
	FO(f2.features, sf.features, multiViewport);
	FO(f2.features, sf.features, occlusionQueryPrecise);
	FR(f11, s11, storageBuffer16BitAccess);
	FR(f11, s11, shaderDrawParameters);
	FO(f11, s11, multiview);
	FR(f12, s12, bufferDeviceAddress);
	FR(f12, s12, vulkanMemoryModel);
	FR(f12, s12, vulkanMemoryModelDeviceScope);
	FR(f12, s12, scalarBlockLayout);
	FR(f12, s12, shaderInt8);
	FR(f12, s12, storageBuffer8BitAccess);
	FR(f12, s12, uniformBufferStandardLayout);
	FR(f12, s12, timelineSemaphore);
	FO(f12, s12, runtimeDescriptorArray);
	FO(f12, s12, descriptorBindingPartiallyBound);
	FO(f12, s12, descriptorBindingUpdateUnusedWhilePending);
	FO(f12, s12, descriptorBindingSampledImageUpdateAfterBind);
	FO(f12, s12, descriptorBindingStorageImageUpdateAfterBind);
	FO(f12, s12, shaderSampledImageArrayNonUniformIndexing);
	FO(f12, s12, shaderStorageImageArrayNonUniformIndexing);
	FO(f12, s12, descriptorBindingUniformTexelBufferUpdateAfterBind);
	FO(f12, s12, descriptorBindingStorageTexelBufferUpdateAfterBind);
	FO(f12, s12, shaderUniformTexelBufferArrayDynamicIndexing);
	FO(f12, s12, shaderStorageTexelBufferArrayDynamicIndexing);
	FO(f12, s12, shaderUniformTexelBufferArrayNonUniformIndexing);
	FO(f12, s12, shaderStorageTexelBufferArrayNonUniformIndexing);
	FO(f12, s12, samplerMirrorClampToEdge);
	FO(f12, s12, shaderSubgroupExtendedTypes);
	FO(f12, s12, subgroupBroadcastDynamicId);
	FO(f12, s12, hostQueryReset);
	FO(f12, s12, shaderOutputLayer);
	FO(f12, s12, shaderOutputViewportIndex);
	FO(f12, s12, separateDepthStencilLayouts);
	FR(f13, s13, dynamicRendering);
	FR(f13, s13, synchronization2);
	FR(f13, s13, shaderDemoteToHelperInvocation);
	FR(f13, s13, shaderTerminateInvocation);
	FR(f13, s13, maintenance4);
	FO(f13, s13, subgroupSizeControl);
	FO(f13, s13, computeFullSubgroups);
	FO(f13, s13, robustImageAccess);
	FO(f13, s13, shaderZeroInitializeWorkgroupMemory);
	FO(f13, s13, pipelineCreationCacheControl);
	FO(f13, s13, inlineUniformBlock);
	FO(f13, s13, shaderIntegerDotProduct);
	FO(f13, s13, privateData);
	if (has_rob2) {
		FO(er, sr, nullDescriptor);
		FO(er, sr, robustImageAccess2);
	}
	if (has_line)
		FO(el, sl, bresenhamLines);
	if (has_lr)
		FO(elr, slr, primitiveTopologyListRestart);
#undef FR
#undef FO
	*why = "Vulkan 1.3 dynamicRendering, synchronization2 and timelineSemaphore are required";
	if (!f13.dynamicRendering || !f13.synchronization2 || !f12.timelineSemaphore)
		goto fail;
	d->bda = f12.bufferDeviceAddress;
	d->list_restart = has_lr && elr.primitiveTopologyListRestart;
	d->shader_ok = !miss;
	d->aniso = sf.features.samplerAnisotropy;
	d->bl_why = miss ? miss : NULL;
	d->shader_why = miss;
	/* 0.5: written textures are storage images of binding 1, declared without a format, as large as binding 0 */
	d->storage_ok = f2.features.shaderStorageImageWriteWithoutFormat && f2.features.shaderStorageImageReadWithoutFormat &&
	                f12.descriptorBindingStorageImageUpdateAfterBind && f12.shaderStorageImageArrayNonUniformIndexing &&
	                p12.maxDescriptorSetUpdateAfterBindStorageImages >= UVK_BL_TEX &&
	                p12.maxPerStageDescriptorUpdateAfterBindStorageImages >= UVK_BL_TEX;
	d->bl_scount = d->storage_ok ? UVK_BL_TEX : 1;
	const char *exts[6] = { VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME };
	uint32_t next = 1;
	if (has_rob2)
		exts[next++] = "VK_EXT_robustness2";
	if (has_line)
		exts[next++] = "VK_EXT_line_rasterization";
	if (d->list_restart)
		exts[next++] = "VK_EXT_primitive_topology_list_restart";
	/* h15: blend enable, equation and write mask dynamic all three or not at all (one pipeline key then leaves the
	   whole blend state out); alpha-to-coverage on its own. XNU_UM_METAL_SHARE=0: neither, no sharing (A/B) */
	VkPhysicalDeviceExtendedDynamicState3FeaturesEXT e3 = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT };
	const char *sh = getenv("XNU_UM_METAL_SHARE");
	d->share_on = !(sh && sh[0] == '0');
	if (has_eds3 && d->share_on) {
		e3.extendedDynamicState3ColorBlendEnable = s3.extendedDynamicState3ColorBlendEnable;
		e3.extendedDynamicState3ColorBlendEquation = s3.extendedDynamicState3ColorBlendEquation;
		e3.extendedDynamicState3ColorWriteMask = s3.extendedDynamicState3ColorWriteMask;
		e3.extendedDynamicState3AlphaToCoverageEnable = s3.extendedDynamicState3AlphaToCoverageEnable;
		d->dyn_blend = e3.extendedDynamicState3ColorBlendEnable && e3.extendedDynamicState3ColorBlendEquation &&
		               e3.extendedDynamicState3ColorWriteMask;
		d->dyn_a2c = e3.extendedDynamicState3AlphaToCoverageEnable;
		if (d->dyn_blend || d->dyn_a2c) {
			e3.pNext = f2.pNext;
			f2.pNext = &e3;
			exts[next++] = "VK_EXT_extended_dynamic_state3";
		}
	}
	VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1,
	                           .pQueueCreateInfos = &qci, .enabledExtensionCount = next, .ppEnabledExtensionNames = exts };
	*why = "vkCreateDevice";
	if (vkCreateDevice(d->phys, &dci, NULL, &d->dev) != VK_SUCCESS)
		goto fail;
	vkGetDeviceQueue(d->dev, d->qfam, 0, &d->q);
	d->getHostPtrProps = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(d->dev,
	                     "vkGetMemoryHostPointerPropertiesEXT");
	if (d->dyn_blend) {
		d->setBlendEnable = (PFN_vkCmdSetColorBlendEnableEXT)vkGetDeviceProcAddr(d->dev, "vkCmdSetColorBlendEnableEXT");
		d->setBlendEquation = (PFN_vkCmdSetColorBlendEquationEXT)vkGetDeviceProcAddr(d->dev,
		                      "vkCmdSetColorBlendEquationEXT");
		d->setWriteMask = (PFN_vkCmdSetColorWriteMaskEXT)vkGetDeviceProcAddr(d->dev, "vkCmdSetColorWriteMaskEXT");
		if (!d->setBlendEnable || !d->setBlendEquation || !d->setWriteMask)
			d->dyn_blend = 0;
	}
	if (d->dyn_a2c) {
		d->setA2C = (PFN_vkCmdSetAlphaToCoverageEnableEXT)vkGetDeviceProcAddr(d->dev,
		            "vkCmdSetAlphaToCoverageEnableEXT");
		if (!d->setA2C)
			d->dyn_a2c = 0;
	}
	pthread_mutex_init(&d->vs_lk, NULL);
	pthread_cond_init(&d->vs_cv, NULL);
	VkSemaphoreTypeCreateInfo stc = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
	                                  .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE };
	VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &stc };
	*why = "timeline semaphore";
	if (!d->getHostPtrProps || vkCreateSemaphore(d->dev, &sci, NULL, &d->tl) != VK_SUCCESS)
		goto fail;
	if (d->shader_ok)
		uvki_bindless_init(d);           /* failure only refuses textured pipelines (d->bl_why) */
	{   /* Depth24Unorm_Stencil8: D24S8 where the device renders to it, else D32S8 (as the translator chooses) */
		VkFormatProperties fp;
		vkGetPhysicalDeviceFormatProperties(d->phys, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
		uvki_set_d24s8(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT ?
		               VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT);
	}
	uvki_fmt_init(d);
	/* the alignment every guest buffer binding needs (probe buffer with the real usage and external info) */
	VkExternalMemoryBufferCreateInfo xb = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
	                                        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
	d->buf_usage = BUF_USAGE | (d->bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0);
	VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &xb, .size = 4096,
		.usage = d->buf_usage };
	VkBuffer probe;
	if (vkCreateBuffer(d->dev, &bci, NULL, &probe) != VK_SUCCESS)
		goto fail;
	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(d->dev, probe, &mr);
	vkDestroyBuffer(d->dev, probe, NULL);
	d->buf_align = mr.alignment < 16 ? 16 : mr.alignment;
	pthread_mutex_init(&d->lk, NULL);
	pthread_cond_init(&d->cv, NULL);
	d->cappend = 1024;
	d->pend = calloc(d->cappend, sizeof(*d->pend));
	d->collect_efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	*why = "completion thread";
	if (!d->pend || d->collect_efd < 0 || pthread_create(&d->thr, NULL, completer, d))
		goto fail;
	if (info) {
		memset(info, 0, sizeof(*info));
		snprintf(info->name, sizeof(info->name), "%.63s", pp.deviceName);
		info->vendor_id = pp.vendorID;
		info->device_id = pp.deviceID;
		memcpy(info->cache_uuid, pp.pipelineCacheUUID, sizeof(info->cache_uuid));
		info->driver_version = pp.driverVersion;
		info->cpu = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
		for (uint32_t i = 0; i < d->mp.memoryHeapCount; i++)
			if (d->mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
				info->device_local_bytes += d->mp.memoryHeaps[i].size;
	}
	*out = d;
	*why = NULL;
	return 0;
fail:
	if (d->dev)
		vkDestroyDevice(d->dev, NULL);
	if (d->inst)
		vkDestroyInstance(d->inst, NULL);
	free(d->pend);
	free(d);
	return -DE_NOTSUP;
}

int uvk_create(const char *match, int validate, struct uvk_dev **out, struct uvk_info *info, const char **why)
{
	return dev_create(match, validate, out, info, why, NULL);
}

static void free_garbage(struct uvk_dev *d, struct garbage *g);

void uvk_collect(struct uvk_dev *d)
{
	uint64_t junk;
	if (read(d->collect_efd, &junk, 8) < 0) { /* nothing signalled; collect anyway */ }
	uint64_t done = 0;
	vkGetSemaphoreCounterValue(d->dev, d->tl, &done);
	uint32_t k = 0;
	for (uint32_t i = 0; i < d->ng; i++) {
		if (d->g[i].value <= done)
			free_garbage(d, &d->g[i]);
		else
			d->g[k++] = d->g[i];
	}
	d->ng = k;
}

int uvk_collect_fd(struct uvk_dev *d) { return d->collect_efd; }

void uvk_pipe_wake_policy(struct uvk_dev *d, int on) { d->wake_on = on; }

int uvk_pipe_wake(struct uvk_dev *d)
{
	uint32_t n = __atomic_load_n(&d->pipe_del, __ATOMIC_RELAXED);
	if (!d->wake_on || d->wake_pending || n == d->pipe_del_woken)
		return 0;
	if (!d->wake_fence) {
		VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
		if (vkCreateFence(d->dev, &fi, NULL, &d->wake_fence) != VK_SUCCESS) {
			d->wake_fence = VK_NULL_HANDLE;
			d->wake_on = 0;
			return 0;
		}
	}
	/* lavapipe frees the queued VkPipelines at the end of each submit, after signalling it: the empty submit frees
	   them, the fence-only submit after it (the same serial submit thread) says that has happened */
	VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
	pthread_mutex_lock(&d->lk);
	VkResult r = vkQueueSubmit(d->q, 1, &si, VK_NULL_HANDLE);
	if (r == VK_SUCCESS)
		r = vkQueueSubmit(d->q, 0, NULL, d->wake_fence);
	pthread_mutex_unlock(&d->lk);
	if (r != VK_SUCCESS)
		return 0;
	d->wake_n = n - d->pipe_del_woken;
	d->pipe_del_woken = n;
	d->wake_pending = 1;
	return 1;
}

int uvk_pipe_wake_pending(const struct uvk_dev *d) { return d->wake_pending; }

int uvk_pipe_wake_done(struct uvk_dev *d, uint32_t *n)
{
	if (!d->wake_pending || vkGetFenceStatus(d->dev, d->wake_fence) != VK_SUCCESS)
		return 0;
	vkResetFences(d->dev, 1, &d->wake_fence);
	d->wake_pending = 0;
	d->wakes++;
	*n = d->wake_n;
	return 1;
}

static void jw_stop(struct uvk_dev *d);   /* h29 */

void uvk_destroy(struct uvk_dev *d)
{
	if (!d)
		return;
	jw_stop(d);
	wait_processed(d, d->submitted);
	pthread_mutex_lock(&d->lk);
	d->stop = 1;
	pthread_cond_broadcast(&d->cv);
	pthread_mutex_unlock(&d->lk);
	pthread_join(d->thr, NULL);
	vkDeviceWaitIdle(d->dev);
	uvk_collect(d);
	uvki_dev_m3_fini(d);
	free(d->g);
	vkDestroySemaphore(d->dev, d->tl, NULL);
	if (d->wake_fence)
		vkDestroyFence(d->dev, d->wake_fence, NULL);
	vkDestroyDevice(d->dev, NULL);
	vkDestroyInstance(d->inst, NULL);
	close(d->collect_efd);
	free(d->pend);
	free(d->dm);
	free(d);
}

/* ------------------------------------------------------------------ memory objects */
int uvk_mem_import(struct uvk_dev *d, void *hva, uint64_t size, int readonly, struct uvk_mem **out)
{
	*out = NULL;
	if (!size || ((uintptr_t)hva % d->host_align) || (size % d->host_align))
		return -DE_INVAL;
	VkMemoryHostPointerPropertiesEXT hp = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
	if (d->getHostPtrProps(d->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, hva, &hp) != VK_SUCCESS)
		return -DE_NOTSUP;
	int t = uvki_memtype(d, hp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	if (t < 0)
		t = uvki_memtype(d, hp.memoryTypeBits, 0);
	if (t < 0)
		return -DE_NOTSUP;
	struct uvk_mem *m = calloc(1, sizeof(*m));
	if (!m)
		return -DE_NOMEM;
	VkImportMemoryHostPointerInfoEXT imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
		.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = hva };
	VkMemoryAllocateFlagsInfo fi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
	                                 .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
	if (d->bda)
		imp.pNext = &fi;
	VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = size,
	                            .memoryTypeIndex = (uint32_t)t };
	if (vkAllocateMemory(d->dev, &ai, NULL, &m->vk) != VK_SUCCESS) {
		free(m);
		return -DE_NOMEM;
	}
	m->size = size;
	m->type = (uint32_t)t;
	m->readonly = readonly;
	m->refs = 1;
	*out = m;
	return 0;
}

static void mem_unref(struct uvk_dev *d, struct uvk_mem *m)
{
	if (m && --m->refs == 0) {
		uvki_FreeMemory(d, m->vk);
		free(m);
	}
}

void uvk_mem_release(struct uvk_dev *d, struct uvk_mem *m)
{
	if (!m)
		return;
	/* GPU work already submitted may touch it: finish that first (the caller unmaps right after). h28: only the
	   submits whose command buffers used it (uvki_use_mem lists every way one reaches guest memory: see
	   tools/h15/edit23.py); one still being recorded is abandoned at its commit (revoked) */
	uint64_t want = d->rel_wide ? d->submitted : __atomic_load_n(&m->last_sub, __ATOMIC_ACQUIRE);
	__atomic_add_fetch(&d->rel_n, 1, __ATOMIC_RELAXED);
	pthread_mutex_lock(&d->lk);
	int busy = d->processed < want;
	pthread_mutex_unlock(&d->lk);
	if (busy) {
		uint64_t t0 = uvki_now_ns();
		wait_processed(d, want);
		__atomic_add_fetch(&d->rel_waited, 1, __ATOMIC_RELAXED);
		__atomic_add_fetch(&d->rel_wait_ns, uvki_now_ns() - t0, __ATOMIC_RELAXED);
	}
	m->revoked = 1;
	mem_unref(d, m);
}

/* ------------------------------------------------------------------ slots */
struct uvk_slot *uvk_slot_create(struct uvk_dev *d, const struct uvk_slot_hooks *h)
{
	struct uvk_slot *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->d = d;
	s->h = *h;
	VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = d->qfam };
	if (vkCreateCommandPool(d->dev, &pci, NULL, &s->pool) != VK_SUCCESS) {
		free(s);
		return NULL;
	}
	if (uvki_slot_m3_init(s)) {
		vkDestroyCommandPool(d->dev, s->pool, NULL);
		free(s);
		return NULL;
	}
	return s;
}

/* only what uvk_slot_create made: uvk_slot_destroy's device-wide steps (wait for all work, collect, the garbage list,
   the pipeline waiters) are the main thread's and have nothing of a slot that never ran anything */
void uvk_slot_discard(struct uvk_slot *s)
{
	if (!s)
		return;
	struct uvk_dev *d = s->d;
	if (s->zero_vk) {
		vkDestroyBuffer(d->dev, s->zero_vk, NULL);
		uvki_FreeMemory(d, s->zero_mem);
	}
	vkDestroyCommandPool(d->dev, s->pool, NULL);
	free(s);
}

void uvki_free_ebuf(struct uvk_dev *d, struct ebuf *b)
{
	if (b->vk)
		vkDestroyBuffer(d->dev, b->vk, NULL);
	if (b->own)
		uvki_FreeMemory(d, b->own);
	mem_unref(d, b->mem);
	memset(b, 0, sizeof(*b));
}

/* h23: the texture reuse pool (see etex.poolable) */
#define TPOOL_MAX_N     64u
#define TPOOL_MAX_BYTES (16ull << 20)
#define TPOOL_MAX_AGE   5000000000ull

static void tex_destroy_raw(struct uvk_dev *d, struct etex *t)
{
	for (uint32_t i = 0; i < t->nav; i++)
		uvki_DestroyImageView(d, t->av[i]);
	if (t->sview)
		uvki_DestroyImageView(d, t->sview);
	if (t->stview)
		uvki_DestroyImageView(d, t->stview);
	vkDestroyImage(d->dev, t->vk, NULL);
	uvki_FreeMemory(d, t->own);
}

static void tpool_drop(struct uvk_slot *s, uint32_t i)   /* entry i, keeping the order */
{
	s->tpool_bytes -= s->tpool[i].bytes;
	tex_destroy_raw(s->d, &s->tpool[i]);
	memmove(&s->tpool[i], &s->tpool[i + 1], (s->ntpool - i - 1) * sizeof(*s->tpool));
	s->ntpool--;
}

static void tpool_drain(struct uvk_slot *s)
{
	while (s->ntpool)
		tpool_drop(s, s->ntpool - 1);
}

static void tpool_age(struct uvk_slot *s, uint64_t now)
{
	while (s->ntpool && now - s->tpool[0].t_pooled > TPOOL_MAX_AGE)
		tpool_drop(s, 0);
}

/* 1: t (its GPU work retired, lin and dmem already released) is kept in its slot's pool; 0: destroy it */
static int tpool_put(struct uvk_slot *s, const struct etex *t)
{
	if (!t->poolable || t->dmem || !t->vk || t->bytes > TPOOL_MAX_BYTES)
		return 0;
	uint64_t now = uvki_now_ns();
	tpool_age(s, now);
	while (s->ntpool && (s->ntpool >= TPOOL_MAX_N || s->tpool_bytes + t->bytes > TPOOL_MAX_BYTES))
		tpool_drop(s, 0);
	if (s->ntpool == s->captpool) {
		uint32_t nc = s->captpool ? s->captpool * 2 : 16;
		struct etex *n = realloc(s->tpool, nc * sizeof(*n));
		if (!n)
			return 0;
		s->tpool = n;
		s->captpool = nc;
	}
	struct etex *e = &s->tpool[s->ntpool++];
	memset(e, 0, sizeof(*e));
	e->vk = t->vk;
	e->own = t->own;
	e->fmt = t->fmt;
	e->aspect = t->aspect;
	e->layers = t->layers;
	e->sview = t->sview;
	e->stview = t->stview;
	e->sampled = t->sampled;
	e->storage = t->storage;
	memcpy(e->av, t->av, sizeof(e->av));
	memcpy(e->avk, t->avk, sizeof(e->avk));
	e->nav = t->nav;
	e->poolable = 1;
	e->key = t->key;
	e->bytes = t->bytes;
	e->t_pooled = now;
	s->tpool_bytes += t->bytes;
	return 1;
}

/* a texture like key from s's pool (calloc'ed, as fresh as a new one but for its Vulkan objects), or NULL */
static struct etex *tpool_take(struct uvk_slot *s, const struct tkey *key)
{
	tpool_age(s, uvki_now_ns());
	for (uint32_t i = s->ntpool; i-- > 0;) {   /* the newest first */
		if (memcmp(&s->tpool[i].key, key, sizeof(*key)))
			continue;
		struct etex *t = malloc(sizeof(*t));
		if (!t)
			return NULL;
		*t = s->tpool[i];
		t->t_pooled = 0;
		s->tpool_bytes -= t->bytes;
		memmove(&s->tpool[i], &s->tpool[i + 1], (s->ntpool - i - 1) * sizeof(*s->tpool));
		s->ntpool--;
		return t;
	}
	return NULL;
}

void uvk_release_stats(struct uvk_dev *d, uint64_t *n, uint64_t *waited, uint64_t *wait_ns)
{
	*n = __atomic_load_n(&d->rel_n, __ATOMIC_RELAXED);
	*waited = __atomic_load_n(&d->rel_waited, __ATOMIC_RELAXED);
	*wait_ns = __atomic_load_n(&d->rel_wait_ns, __ATOMIC_RELAXED);
}

void uvk_close_stats(struct uvk_dev *d, uint64_t *n, uint64_t *waited, uint64_t *wait_ns)
{
	*n = __atomic_load_n(&d->close_n, __ATOMIC_RELAXED);
	*waited = __atomic_load_n(&d->close_waited, __ATOMIC_RELAXED);
	*wait_ns = __atomic_load_n(&d->close_wait_ns, __ATOMIC_RELAXED);
}

int uvk_live_counts(struct uvk_dev *d, int64_t *samplers, int64_t *views, uint32_t *garbage)
{
#if UMTL_TEST_LIVE
	uvk_collect(d);   /* what retired goes first: the counts are then what is still owed */
	*samplers = __atomic_load_n(&d->live_smp, __ATOMIC_RELAXED);
	*views = __atomic_load_n(&d->live_view, __ATOMIC_RELAXED);
	*garbage = d->ng;
	return 0;
#else
	(void)d;
	*samplers = *views = 0;
	*garbage = 0;
	return -1;
#endif
}

void uvk_texpool_stats(struct uvk_dev *d, uint64_t *made, uint64_t *reused, uint64_t *zeroed)
{
	*zeroed = __atomic_load_n(&d->tp_zeroed, __ATOMIC_RELAXED);
	*made = d->tp_made;
	*reused = d->tp_reused;
}

static void free_garbage(struct uvk_dev *d, struct garbage *g)
{
	switch (g->type) {
	case G_BUF:
		uvki_free_ebuf(d, &g->u.b);
		break;
	case G_TEX:
		uvki_free_ebuf(d, &g->u.t.lin);
		mem_unref(d, g->u.t.dmem);
		g->u.t.dmem = NULL;
		if (!(g->slot && g->u.t.poolable && tpool_put(g->slot, &g->u.t)))   /* h23 */
			tex_destroy_raw(d, &g->u.t);
		break;
	case G_VIEW:
		uvki_DestroyImageView(d, g->u.view);
		break;
	case G_PENT:
		uvki_pent_unref(d, g->u.pent);
		break;
	case G_BIDX:
		uvki_bidx_free(d, g);
		break;
	case G_CB: {
		struct uvk_slot *s = g->slot;
		GROW(s->free_cb, s->nfree, s->capfree);
		s->free_cb[s->nfree++] = g->u.cb;
		break;
	}
	}
}

/* defer g until the open CB (if any) completes, else until everything submitted so far completes */
void uvki_defer(struct uvk_slot *s, struct garbage g)
{
	if (s->cur) {
		GROW(s->cbg, s->ncbg, s->capcbg);
		s->cbg[s->ncbg++] = g;
		return;
	}
	struct uvk_dev *d = s->d;
	g.value = d->submitted;
	GROW(d->g, d->ng, d->capg);
	d->g[d->ng++] = g;
}

void uvk_slot_destroy(struct uvk_slot *s)
{
	if (!s)
		return;
	struct uvk_dev *d = s->d;
	/* P-MTL-KA: only this slot's own submits (every one is <= last_value; the queue completes in order), not all the
	   device's: a close of an idle slot no longer waits for another slot's long command buffer (fl1 e: 7.45 s and
	   5.1 s for slots with no work in flight). XNU_UM_METALD_REL_WIDE=1 (test builds only) keeps the old device-wide
	   wait, as for releases (h28) */
	const uint64_t want = d->rel_wide ? d->submitted : s->last_value;
	pthread_mutex_lock(&d->lk);
	const int busy = d->processed < want;
	pthread_mutex_unlock(&d->lk);
	if (busy) {
		const uint64_t t0 = uvki_now_ns();
		wait_processed(d, want);
		__atomic_add_fetch(&d->close_waited, 1, __ATOMIC_RELAXED);
		__atomic_add_fetch(&d->close_wait_ns, uvki_now_ns() - t0, __ATOMIC_RELAXED);
	}
	__atomic_add_fetch(&d->close_n, 1, __ATOMIC_RELAXED);
	if (s->cur)
		vkFreeCommandBuffers(d->dev, s->pool, 1, &s->cur);
	s->cur = NULL;
	if (s->pro)
		vkFreeCommandBuffers(d->dev, s->pool, 1, &s->pro);
	s->pro = NULL;
	for (uint32_t i = 0; i < s->ncbg; i++)
		if (s->cbg[i].type != G_CB)
			free_garbage(d, &s->cbg[i]);
	/* device garbage of this slot's CBs must go back before the pool dies */
	uvk_collect(d);
	tpool_drain(s);   /* h23: after the collect, which may still have pooled some */
	/* What stays is newer than this slot's work: garbage is stamped with the device-wide d->submitted when it is
	   released, so with the per-slot wait above a texture of this slot released after another slot's submit is still
	   queued here. It only waits for that later value; it must not go back into this slot's pool (freed below): it is
	   destroyed instead. The slot's command buffers go with the pool (each submitted one is <= last_value: done).
	   Every kind that names its slot (only G_TEX, G_BIDX and G_CB do; G_BUF, G_VIEW and G_PENT hold device objects
	   only) is handed over here, so nothing reaches into the freed slot later (k1: G_BIDX did, ed50abae):
	     G_TEX  no slot: destroyed when it retires (free_garbage), not pooled
	     G_BIDX no slot: its set-1 element and index die with the slot's descriptor pool and lists (below); its
	            samplers or views are destroyed when it retires (uvki_bidx_free)
	     G_CB   dropped: freed with the pool */
	uint32_t k = 0;
	for (uint32_t i = 0; i < d->ng; i++) {
		struct garbage *g = &d->g[i];
		if (g->slot != s) {
			d->g[k++] = *g;
			continue;
		}
		switch (g->type) {
		case G_CB:
			break;
		case G_TEX:
		case G_BIDX:
			g->slot = NULL;
			d->g[k++] = *g;
			break;
		default:   /* a kind that names a slot without a handover rule: keep the device objects, log it */
			fprintf(stderr, "metald: slot close: garbage kind %d named the slot; kept without it\n", (int)g->type);
			g->slot = NULL;
			d->g[k++] = *g;
			break;
		}
	}
	d->ng = k;
	uvki_slot_m3_fini(s);
	vkDestroyCommandPool(d->dev, s->pool, NULL);
	free(s->free_cb);
	free(s->dirty);
	free(s->mems);
	free(s->cbg);
	free(s->tpool);
	free(s);
}

/* ------------------------------------------------------------------ formats */
static VkFormat g_d24s8 = VK_FORMAT_D32_SFLOAT_S8_UINT;   /* one device per process; set before any slot exists */
void uvki_set_d24s8(VkFormat f) { g_d24s8 = f; }

VkFormat uvki_vkfmt(uint32_t mtl)
{
	switch (mtl) {
	case 1:   return VK_FORMAT_R8_UNORM;          /* A8Unorm: same bytes; swizzle matters only for sampling (M3) */
	case 10:  return VK_FORMAT_R8_UNORM;
	case 11:  return VK_FORMAT_R8_SRGB;                   /* h12: optional in Vulkan */
	case 12:  return VK_FORMAT_R8_SNORM;
	case 13:  return VK_FORMAT_R8_UINT;
	case 14:  return VK_FORMAT_R8_SINT;
	case 20:  return VK_FORMAT_R16_UNORM;
	case 22:  return VK_FORMAT_R16_SNORM;
	case 23:  return VK_FORMAT_R16_UINT;
	case 24:  return VK_FORMAT_R16_SINT;
	case 25:  return VK_FORMAT_R16_SFLOAT;
	case 30:  return VK_FORMAT_R8G8_UNORM;
	case 31:  return VK_FORMAT_R8G8_SRGB;                 /* h12: optional in Vulkan */
	case 32:  return VK_FORMAT_R8G8_SNORM;
	case 33:  return VK_FORMAT_R8G8_UINT;
	case 34:  return VK_FORMAT_R8G8_SINT;
	case 53:  return VK_FORMAT_R32_UINT;
	case 54:  return VK_FORMAT_R32_SINT;
	case 55:  return VK_FORMAT_R32_SFLOAT;
	case 60:  return VK_FORMAT_R16G16_UNORM;
	case 62:  return VK_FORMAT_R16G16_SNORM;
	case 63:  return VK_FORMAT_R16G16_UINT;
	case 64:  return VK_FORMAT_R16G16_SINT;
	case 65:  return VK_FORMAT_R16G16_SFLOAT;
	case 70:  return VK_FORMAT_R8G8B8A8_UNORM;
	case 71:  return VK_FORMAT_R8G8B8A8_SRGB;
	case 72:  return VK_FORMAT_R8G8B8A8_SNORM;
	case 73:  return VK_FORMAT_R8G8B8A8_UINT;
	case 74:  return VK_FORMAT_R8G8B8A8_SINT;
	case 80:  return VK_FORMAT_B8G8R8A8_UNORM;
	case 81:  return VK_FORMAT_B8G8R8A8_SRGB;
	case 90:  return VK_FORMAT_A2B10G10R10_UNORM_PACK32;  /* RGB10A2: R in the low bits */
	case 91:  return VK_FORMAT_A2B10G10R10_UINT_PACK32;   /* RGB10A2Uint: R in the low bits, like 90 */
	case 92:  return VK_FORMAT_B10G11R11_UFLOAT_PACK32;   /* RG11B10Float: R in the low 11 bits */
	case 93:  return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;    /* RGB9E5Float: sampled only; optional to render */
	case 94:  return VK_FORMAT_A2R10G10B10_UNORM_PACK32;  /* BGR10A2: B in the low bits */
	case 103: return VK_FORMAT_R32G32_UINT;
	case 104: return VK_FORMAT_R32G32_SINT;
	case 105: return VK_FORMAT_R32G32_SFLOAT;
	case 110: return VK_FORMAT_R16G16B16A16_UNORM;
	case 112: return VK_FORMAT_R16G16B16A16_SNORM;
	case 113: return VK_FORMAT_R16G16B16A16_UINT;
	case 114: return VK_FORMAT_R16G16B16A16_SINT;
	case 115: return VK_FORMAT_R16G16B16A16_SFLOAT;
	case 123: return VK_FORMAT_R32G32B32A32_UINT;
	case 124: return VK_FORMAT_R32G32B32A32_SINT;
	case 125: return VK_FORMAT_R32G32B32A32_SFLOAT;
	case 250: return VK_FORMAT_D16_UNORM;
	case 252: return VK_FORMAT_D32_SFLOAT;
	case 253: return VK_FORMAT_S8_UINT;
	case 255: return g_d24s8;
	case 260: return VK_FORMAT_D32_SFLOAT_S8_UINT;
	default:  return VK_FORMAT_UNDEFINED;
	}
}

int uvki_fmt_class(uint32_t mtl)
{
	switch (mtl) {
	case 13: case 23: case 33: case 53: case 63: case 73: case 91: case 103: case 113: case 123:
		return 1;
	case 14: case 24: case 34: case 54: case 64: case 74: case 104: case 114: case 124:
		return 2;
	default:
		return 0;
	}
}

/* h12: at device creation (after uvki_set_d24s8), every mapped Metal format's features, once */
void uvki_fmt_init(struct uvk_dev *d)
{
	d->nfmtp = 0;
	for (uint32_t mtl = 1; mtl < 300 && d->nfmtp < UVK_NFMT; mtl++) {
		VkFormat f = uvki_vkfmt(mtl);
		if (f == VK_FORMAT_UNDEFINED)
			continue;
		VkFormatProperties fp;
		vkGetPhysicalDeviceFormatProperties(d->phys, f, &fp);
		d->fmtp[d->nfmtp++] = (struct uvk_fmtp){ mtl, f, fp.optimalTilingFeatures, 0 };
	}
	/* what this device lacks, once: a texture needing it is refused (sampling, rendering) or loses it (storage) */
	char lack[4][512];
	size_t ll[4] = { 0, 0, 0, 0 };
	static const VkFormatFeatureFlags bit[4] = { VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT,
		VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT };
	for (int k = 0; k < 4; k++)
		lack[k][0] = 0;
	for (uint32_t i = 0; i < d->nfmtp; i++) {
		const struct umtl_pixfmt *pf = umtl_pixfmt(d->fmtp[i].mtl);
		if (!pf || pf->kind)
			continue;                   /* colour formats only: depth/stencil are checked as before */
		for (int k = 0; k < 4; k++) {
			if ((d->fmtp[i].opt & bit[k]) || (k == 1 && !pf->renderable) || (k == 2 && uvki_fmt_class(pf->mtl)) ||
			    (k == 2 && !(d->fmtp[i].opt & bit[1])) || ll[k] >= sizeof(lack[k]) - 32)
				continue;
			const char *n = uxl_pixel_format_name(pf->mtl);
			ll[k] += (size_t)snprintf(lack[k] + ll[k], sizeof(lack[k]) - ll[k], "%s%s", ll[k] ? " " : "", n ? n : "?");
		}
	}
	fprintf(stderr, "metald: %u pixel formats; none of: sampling [%s], rendering [%s], blending [%s], storage [%s]\n",
	        d->nfmtp, lack[0], lack[1], lack[2], lack[3]);
}

struct uvk_fmtp *uvki_fmtp(struct uvk_dev *d, uint32_t mtl)
{
	for (uint32_t i = 0; i < d->nfmtp; i++)
		if (d->fmtp[i].mtl == mtl)
			return &d->fmtp[i];
	return NULL;
}

struct uvk_fmtp *uvki_fmtp_vk(struct uvk_dev *d, VkFormat f)
{
	for (uint32_t i = 0; i < d->nfmtp; i++)
		if (d->fmtp[i].vk == f)
			return &d->fmtp[i];
	return NULL;
}

/* h13 (wire 0.8): what this device does with Metal format mtl, as UMTL_FMT_* bits. The one rule: e_texture_create
   refuses exactly where these say (no COPY: any texture of it; ShaderRead without SAMPLE; RenderTarget without
   RENDER), pipelines blend exactly where BLEND says, ShaderWrite gets a storage image where STORAGE says, and the
   guest gets these bits in its RESP_FORMATS record (uvk_fmt_record), so it can refuse locally first.
   Every image is made with TRANSFER_SRC and TRANSFER_DST use (uploads, downloads, clears, blits): a format without
   both transfer features cannot be made at all. */
uint8_t uvki_fmt_caps(struct uvk_dev *d, uint32_t mtl)
{
	const struct umtl_pixfmt *pf = umtl_pixfmt(mtl);
	const struct uvk_fmtp *fp = uvki_fmtp(d, mtl);
	const VkFormatFeatureFlags copy = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
	if (!pf || !fp || (fp->opt & copy) != copy)
		return 0;
	const VkFormatFeatureFlags have = fp->opt;
	uint8_t c = UMTL_FMT_COPY;
	if (have & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
		c |= UMTL_FMT_SAMPLE;
	if (have & (pf->kind == 0 ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
		c |= UMTL_FMT_RENDER;
	if (pf->kind == 0 && (c & UMTL_FMT_RENDER) && !uvki_fmt_class(mtl) &&
	    (have & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT))
		c |= UMTL_FMT_BLEND;
	if (pf->kind == 0 && d->storage_ok && (have & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
		c |= UMTL_FMT_STORAGE;
	return c;
}

/* h13: the RESP_FORMATS record for this device: every format the decoder accepts (umtl_pixfmt), ascending, with its
   uvki_fmt_caps bits. Returns its size (16 + 4 * count, padded to 8), 0 if cap is too small. */
uint32_t uvk_fmt_record(struct uvk_dev *d, void *buf, uint32_t cap)
{
	struct umtl_fmt_caps f[UMTL_MAX_FMTS];
	uint32_t n = 0;
	for (uint32_t mtl = 0; mtl <= 0xffffu && n < UMTL_MAX_FMTS; mtl++)
		if (umtl_pixfmt(mtl))
			f[n++] = (struct umtl_fmt_caps){ (uint16_t)mtl, uvki_fmt_caps(d, mtl), 0 };
	uint32_t size = (uint32_t)(sizeof(struct umtl_resp_formats) + n * sizeof(f[0]) + 7) & ~7u;
	if (!n || size > cap)
		return 0;
	struct umtl_resp_formats r;
	memset(&r, 0, sizeof(r));
	memset(buf, 0, size);
	r.h.op = UMTL_RESP_FORMATS;
	r.h.size = size;
	r.count = n;
	memcpy(buf, &r, sizeof(r));
	memcpy((uint8_t *)buf + sizeof(r), f, n * sizeof(f[0]));
	return size;
}

_Static_assert(sizeof(struct umtl_tex_limit) == 10 && sizeof(struct umtl_texlimits_fmt) == 44,
               "wire 0.9 texture limit layout");

static uint16_t cap16(uint32_t v, uint32_t lim) { return (uint16_t)(v < lim ? v : lim); }

/* h14 (wire 0.9): the RESP_TEXLIMITS record: for the RESP_FORMATS formats, in its order, per shape what
   vkGetPhysicalDeviceImageFormatProperties allows (umtl.h: usage from the caps, no storage, flags 0 or CUBE), capped
   at the wire limits. Returns its size, 0 if cap is too small. */
uint32_t uvk_texlimits_record(struct uvk_dev *d, void *buf, uint32_t cap)
{
	uint32_t n = 0;
	for (uint32_t mtl = 0; mtl <= 0xffffu; mtl++)
		n += umtl_pixfmt(mtl) != NULL;
	uint32_t size = (uint32_t)(sizeof(struct umtl_resp_texlimits) + n * sizeof(struct umtl_texlimits_fmt) + 7) & ~7u;
	if (!n || n > UMTL_MAX_FMTS || size > cap)
		return 0;
	memset(buf, 0, size);
	struct umtl_resp_texlimits r = { { UMTL_RESP_TEXLIMITS, 0, size }, n, 0 };
	memcpy(buf, &r, sizeof(r));
	uint8_t *at = (uint8_t *)buf + sizeof(r);
	for (uint32_t mtl = 0; mtl <= 0xffffu; mtl++) {
		const struct umtl_pixfmt *pf = umtl_pixfmt(mtl);
		if (!pf)
			continue;
		struct umtl_texlimits_fmt e;
		memset(&e, 0, sizeof(e));
		e.mtl = (uint16_t)mtl;
		const uint8_t caps = uvki_fmt_caps(d, mtl);
		VkFormat f = uvki_vkfmt(mtl);
		VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		if (caps & UMTL_FMT_SAMPLE)
			usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
		if (caps & UMTL_FMT_RENDER)
			usage |= pf->kind ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
		for (int k = 0; k < UMTL_TL_N && (caps & UMTL_FMT_COPY); k++) {
			static const VkImageType ty[UMTL_TL_N] = { VK_IMAGE_TYPE_1D, VK_IMAGE_TYPE_2D, VK_IMAGE_TYPE_2D,
			                                           VK_IMAGE_TYPE_3D };
			VkImageFormatProperties p;
			if (vkGetPhysicalDeviceImageFormatProperties(d->phys, f, ty[k], VK_IMAGE_TILING_OPTIMAL, usage,
			        k == UMTL_TL_CUBE ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, &p) != VK_SUCCESS ||
			    !p.maxExtent.width || !p.maxMipLevels || !p.maxArrayLayers)
				continue;
			const uint32_t dim = k == UMTL_TL_3D ? UMTL_MAX_TEX_DIM3D : UMTL_MAX_TEX_DIM;
			struct umtl_tex_limit *t = &e.t[k];
			t->width = cap16(p.maxExtent.width, dim);
			t->height = cap16(p.maxExtent.height, k == UMTL_TL_1D ? 1 : dim);
			t->depth = cap16(p.maxExtent.depth, k == UMTL_TL_3D ? UMTL_MAX_TEX_DIM3D : 1);
			t->layers = cap16(k == UMTL_TL_CUBE ? p.maxArrayLayers / 6 : p.maxArrayLayers, UMTL_MAX_LAYERS);
			t->mips = (uint8_t)(p.maxMipLevels < UMTL_MAX_MIPS ? p.maxMipLevels : UMTL_MAX_MIPS);
			t->samples = (uint8_t)(p.sampleCounts & 0x7f);
		}
		memcpy(at, &e, sizeof(e));
		at += sizeof(e);
	}
	return size;
}

/* ------------------------------------------------------------------ resources */

/* a VkBuffer over [off, off+len) of guest memory object mem_id, or private device memory if mem_id == 0 */
static int make_ebuf(struct uvk_slot *s, uint32_t mem_id, uint64_t off, uint64_t len, struct ebuf *b)
{
	struct uvk_dev *d = s->d;
	memset(b, 0, sizeof(*b));
	struct uvk_mem *m = NULL;
	uint64_t base = 0;
	if (mem_id) {
		m = s->h.mem_get ? s->h.mem_get(s->h.ctx, mem_id) : NULL;
		if (!m || m->revoked)
			return -DE_NOENT;
		if (off > m->size || len > m->size - off)
			return -DE_INVAL;
		base = off & ~(d->buf_align - 1);
		b->delta = off - base;
	}
	VkExternalMemoryBufferCreateInfo xb = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
	                                        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
	VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = m ? &xb : NULL,
	                           .size = b->delta + len, .usage = d->buf_usage };
	if (vkCreateBuffer(d->dev, &bci, NULL, &b->vk) != VK_SUCCESS)
		return -DE_NOMEM;
	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(d->dev, b->vk, &mr);
	if (m) {
		if ((base % mr.alignment) || !(mr.memoryTypeBits & (1u << m->type)) || vkBindBufferMemory(d->dev, b->vk,
		    m->vk, base) != VK_SUCCESS) {
			uvki_free_ebuf(d, b);
			return -DE_NOTSUP;
		}
		m->refs++;
		b->mem = m;
		b->addr = uvki_buffer_address(d, b->vk);
		return 0;
	}
	if (uvki_alloc(d, &mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1, &b->own) ||
	    vkBindBufferMemory(d->dev, b->vk, b->own, 0) != VK_SUCCESS) {
		uvki_free_ebuf(d, b);
		return -DE_NOMEM;
	}
	b->addr = uvki_buffer_address(d, b->vk);
	return 0;
}

static int e_buffer_create(void *e, struct umtl_obj *o)
{
	struct uvk_slot *s = e;
	struct ebuf *b = calloc(1, sizeof(*b));
	if (!b)
		return -DE_NOMEM;
	int rc = make_ebuf(s, o->mem, o->offset, o->length, b);
	if (rc) {
		free(b);
		return rc;
	}
	o->eng = b;
	return 0;
}

static VkBufferImageCopy region_all(const struct umtl_obj *o, const struct etex *t);

static unsigned g_direct_why_logged;   /* first few refusals of a direct texture, with METALD_VERBOSE */

/* XNU_UM_METALD_NO_DIRECT (any value, host env, read once): always use the shadow image (A/B runs) */
static int getenv_direct_off(void)
{
	static int v = -1;
	if (v < 0)
		v = getenv("XNU_UM_METALD_NO_DIRECT") != NULL;
	return v;
}

/*
 * A shared/managed 2D texture as a LINEAR image over the guest's own pages, when the driver allows importing host
 * memory for it with this usage and lays its rows out exactly as the guest does. Then the GPU reads and writes the
 * guest memory in place: no shadow image, no per-CB upload or download. -DE_NOTSUP: not possible here, the caller
 * makes the shadow image instead.
 */
static int tex_direct(struct uvk_slot *s, struct umtl_obj *o, VkFormat f, VkImageUsageFlags usage,
                      VkImageAspectFlags aspect)
{
	struct uvk_dev *d = s->d;
	if (aspect != VK_IMAGE_ASPECT_COLOR_BIT || o->bytes_per_row % o->fmt->bytes)
		return -DE_NOTSUP;
	VkPhysicalDeviceExternalImageFormatInfo xi = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
		.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
	VkPhysicalDeviceImageFormatInfo2 fi = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, .pNext = &xi,
		.format = f, .type = VK_IMAGE_TYPE_2D, .tiling = VK_IMAGE_TILING_LINEAR, .usage = usage };
	VkExternalImageFormatProperties xp = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES };
	VkImageFormatProperties2 fp = { .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &xp };
	if (vkGetPhysicalDeviceImageFormatProperties2(d->phys, &fi, &fp) != VK_SUCCESS ||
	    !(xp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) ||
	    o->width > fp.imageFormatProperties.maxExtent.width || o->height > fp.imageFormatProperties.maxExtent.height)
		return -DE_NOTSUP;
	struct uvk_mem *m = s->h.mem_get ? s->h.mem_get(s->h.ctx, o->mem) : NULL;
	if (!m || m->revoked)
		return -DE_NOENT;
	if (o->offset > m->size || o->length > m->size - o->offset)
		return -DE_INVAL;
	VkExternalMemoryImageCreateInfo xc = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
		.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
	VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &xc, .imageType = VK_IMAGE_TYPE_2D,
		.format = f, .extent = { o->width, o->height, 1 }, .mipLevels = 1, .arrayLayers = 1,
		.samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR, .usage = usage,
		.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED };   /* the guest's bytes are the contents */
	VkImage img;
	if (vkCreateImage(d->dev, &ici, NULL, &img) != VK_SUCCESS)
		return -DE_NOTSUP;
	VkMemoryRequirements mr;
	vkGetImageMemoryRequirements(d->dev, img, &mr);
	VkImageSubresource sub = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 };
	VkSubresourceLayout sl;
	vkGetImageSubresourceLayout(d->dev, img, &sub, &sl);
	if (!(mr.memoryTypeBits & (1u << m->type)) || (mr.alignment && o->offset % mr.alignment) || sl.offset ||
	    sl.rowPitch != o->bytes_per_row || mr.size > m->size - o->offset ||
	    vkBindImageMemory(d->dev, img, m->vk, o->offset) != VK_SUCCESS) {
		if (g_direct_why_logged++ < 4 && getenv("METALD_VERBOSE"))
			fprintf(stderr, "metald: texture %ux%u not direct: types %#x (mem type %u), align %llu off %llu, "
			        "row pitch %llu vs %u, size %llu\n", o->width, o->height, mr.memoryTypeBits, m->type,
			        (unsigned long long)mr.alignment, (unsigned long long)o->offset,
			        (unsigned long long)sl.rowPitch, o->bytes_per_row, (unsigned long long)mr.size);
		vkDestroyImage(d->dev, img, NULL);
		return -DE_NOTSUP;
	}
	struct etex *t = calloc(1, sizeof(*t));
	if (!t) {
		vkDestroyImage(d->dev, img, NULL);
		return -DE_NOMEM;
	}
	t->vk = img;
	t->fmt = f;
	t->aspect = aspect;
	t->layers = 1;
	t->dmem = m;
	m->refs++;
	o->eng = t;
	return 0;
}

/* h14: one stderr line per format and refusal reason (shape, samples, layout) */
static void tex_refused_log(struct uvk_dev *d, const struct umtl_obj *o, VkFormat f, int why,
                            const VkImageFormatProperties *ifp)
{
	static const uint32_t bit[6] = { 0, 0, 0, 16u, 32u, 64u };
	struct uvk_fmtp *fp = uvki_fmtp(d, o->fmt->mtl);
	if (why < UMTL_REFUSE_SHAPE || why > UMTL_REFUSE_LAYOUT ||
	    (fp && (__atomic_fetch_or(&fp->logged, bit[why], __ATOMIC_RELAXED) & bit[why])))
		return;
	const char *n = uxl_pixel_format_name(o->fmt->mtl);
	char dev[160] = "the device does not make this shape";
	if (ifp)
		snprintf(dev, sizeof(dev), "the device makes up to %ux%ux%u, %u mips, %u layers, sample counts %#x",
		         ifp->maxExtent.width, ifp->maxExtent.height, ifp->maxExtent.depth, ifp->maxMipLevels,
		         ifp->maxArrayLayers, (unsigned)ifp->sampleCounts);
	fprintf(stderr, "metald: texture refused (the slot goes on): MTLPixelFormat%s (%u) as VkFormat %d, type %u %ux%ux%u, "
	        "%u mips, %u layers, %u samples: %s\n", n ? n : "?", o->fmt->mtl, (int)f, o->tex_type, o->width, o->height,
	        o->depth, o->mips, o->layers, o->samples,
	        why == UMTL_REFUSE_LAYOUT ? "its guest memory's offset or rows do not suit the device's copies" : dev);
}

static int e_texture_create(void *e, struct umtl_obj *o)
{
	struct uvk_slot *s = e;
	struct uvk_dev *d = s->d;
	VkFormat f = uvki_vkfmt(o->fmt->mtl);
	if (f == VK_FORMAT_UNDEFINED) {
		o->refuse_why = UMTL_REFUSE_FORMAT;
		return -DE_NOTSUP;
	}
	int cube = o->tex_type == 5 || o->tex_type == 6;
	VkImageType it = (o->tex_type <= 1) ? VK_IMAGE_TYPE_1D : o->tex_type == 7 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
	VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	VkImageAspectFlags aspect = o->fmt->kind == 0 ? VK_IMAGE_ASPECT_COLOR_BIT : o->fmt->kind == 1 ?
		VK_IMAGE_ASPECT_DEPTH_BIT : o->fmt->kind == 2 ? VK_IMAGE_ASPECT_STENCIL_BIT :
		VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	if (o->usage & UMTL_USAGE_SHADER_READ)
		usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
	if (o->usage & UMTL_USAGE_RENDER_TARGET)
		usage |= o->fmt->kind == 0 ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	/* h12: a usage the device has no feature for is refused here (a slot error, never a texture that fails later):
	   ShaderRead needs sampling, RenderTarget rendering. h13: decided by uvki_fmt_caps alone, the bits the guest got
	   in RESP_FORMATS, so a 0.8 guest refuses these itself (nil) and never sends them. */
	struct uvk_fmtp *fp = uvki_fmtp(d, o->fmt->mtl);
	const uint8_t caps = uvki_fmt_caps(d, o->fmt->mtl);
	if (!(caps & UMTL_FMT_COPY)) {
		const char *n = uxl_pixel_format_name(o->fmt->mtl);   /* not even copies: the device lacks the format */
		if (!fp || !(__atomic_fetch_or(&fp->logged, 8u, __ATOMIC_RELAXED) & 8u))
			fprintf(stderr, "metald: texture refused: MTLPixelFormat%s (%u) as VkFormat %d: not a format of this "
			        "device\n", n ? n : "?", o->fmt->mtl, (int)f);
		o->refuse_why = UMTL_REFUSE_FORMAT;
		return -DE_NOTSUP;
	}
	const int no_s = (o->usage & UMTL_USAGE_SHADER_READ) && !(caps & UMTL_FMT_SAMPLE);
	const int no_r = (o->usage & UMTL_USAGE_RENDER_TARGET) && !(caps & UMTL_FMT_RENDER);
	if (no_s || no_r) {
		const char *n = uxl_pixel_format_name(o->fmt->mtl);
		if (!fp || !(__atomic_fetch_or(&fp->logged, 1u, __ATOMIC_RELAXED) & 1u))
			fprintf(stderr, "metald: texture refused: MTLPixelFormat%s (%u) as VkFormat %d: the device cannot %s%s%s\n",
			        n ? n : "?", o->fmt->mtl, (int)f, no_s ? "sample it" : "", no_s && no_r ? " or " : "",
			        no_r ? "render to it" : "");
		o->refuse_why = UMTL_REFUSE_USAGE;
		return -DE_NOTSUP;
	}
	/* 0.5: ShaderWrite: a storage image (kernels write it through binding 1), where the device stores the format.
	   h12: without that feature the texture is still made (apps ask for ShaderWrite they never use) and a kernel
	   write to it is refused when bound, as before; logged once per format */
	VkImageUsageFlags storage = 0;
	if ((o->usage & UMTL_USAGE_SHADER_WRITE) && o->fmt->kind == 0 && o->samples == 1) {
		if (caps & UMTL_FMT_STORAGE)
			storage = VK_IMAGE_USAGE_STORAGE_BIT;
		else if (d->storage_ok && fp && !(__atomic_fetch_or(&fp->logged, 2u, __ATOMIC_RELAXED) & 2u)) {
			const char *n = uxl_pixel_format_name(o->fmt->mtl);
			fprintf(stderr, "metald: MTLPixelFormat%s (%u): no storage images of it on this device: ShaderWrite "
			        "textures of it are made without, kernel writes to them are refused\n", n ? n : "?", o->fmt->mtl);
		}
	}
	usage |= storage;
	VkImageCreateFlags flags = (cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0) |
		(it == VK_IMAGE_TYPE_3D && (o->usage & UMTL_USAGE_RENDER_TARGET) ? VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0) |
		((o->usage & UMTL_USAGE_PIXEL_FORMAT_VIEW) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0);
	uint32_t layers = o->layers * (cube ? 6 : 1);
	if (o->mem && it == VK_IMAGE_TYPE_2D && o->mips == 1 && layers == 1 && o->samples == 1 && !flags &&
	    !getenv_direct_off()) {
		int rc = tex_direct(s, o, f, usage, aspect);
		if (!rc) {
			struct etex *t = o->eng;
			t->sampled = (usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;
			t->storage = storage != 0;
		}
		if (rc != -DE_NOTSUP)
			return rc;   /* 0: the texture is the guest's memory; else a real error */
	}
	VkImageFormatProperties ifp;
	VkResult fr = vkGetPhysicalDeviceImageFormatProperties(d->phys, f, it, VK_IMAGE_TILING_OPTIMAL, usage, flags, &ifp);
	if (fr != VK_SUCCESS && storage) {   /* not as a storage image of this shape: the kernels' writes will be refused */
		usage &= ~storage;
		storage = 0;
		fr = vkGetPhysicalDeviceImageFormatProperties(d->phys, f, it, VK_IMAGE_TILING_OPTIMAL, usage, flags, &ifp);
	}
	/* h14 (wire 0.9): a shape the device does not make is refused (not a slot error: UMTL_RESP_NOTICE), logged once
	   per format and reason; the guest got the limits in UMTL_RESP_TEXLIMITS (uvk_texlimits_record) */
	int why = 0;
	if (fr != VK_SUCCESS || o->mips > ifp.maxMipLevels || layers > ifp.maxArrayLayers ||
	    o->width > ifp.maxExtent.width || o->height > ifp.maxExtent.height || o->depth > ifp.maxExtent.depth)
		why = UMTL_REFUSE_SHAPE;
	else if (!(ifp.sampleCounts & o->samples))
		why = UMTL_REFUSE_SAMPLES;
	if (why) {
		tex_refused_log(d, o, f, why, fr == VK_SUCCESS ? &ifp : NULL);
		o->refuse_why = (uint8_t)why;
		return -DE_NOTSUP;
	}
	struct tkey key;   /* h23 */
	memset(&key, 0, sizeof(key));
	key.mtl = o->fmt->mtl;
	key.type = o->tex_type;
	key.w = o->width;
	key.h = o->height;
	key.d = o->depth;
	key.mips = o->mips;
	key.layers = o->layers;
	key.samples = o->samples;
	key.usage = o->usage;
	d->tp_made++;
	struct etex *t = tpool_take(s, &key);
	if (t) {
		d->tp_reused++;
		goto reused;   /* its image, memory and views exist; the rest is as fresh as calloc's */
	}
	t = calloc(1, sizeof(*t));
	if (!t)
		return -DE_NOMEM;
	t->sampled = (usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;
	t->storage = storage != 0;
	VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = flags, .imageType = it,
		.format = f, .extent = { o->width, o->height, o->depth }, .mipLevels = o->mips, .arrayLayers = layers,
		.samples = (VkSampleCountFlagBits)o->samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
	if (vkCreateImage(d->dev, &ici, NULL, &t->vk) != VK_SUCCESS) {
		free(t);
		return -DE_NOMEM;
	}
	VkMemoryRequirements mr;
	vkGetImageMemoryRequirements(d->dev, t->vk, &mr);
	int ty = uvki_memtype(d, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (ty < 0)
		ty = uvki_memtype(d, mr.memoryTypeBits, 0);
	VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
	                            .memoryTypeIndex = (uint32_t)ty };
	int arc = ty < 0 ? -DE_NOMEM : uvki_AllocateMemory(d, &ai, &t->own);
	if (arc == -DE_BUDGET && s->ntpool) {   /* h23: this slot's idle textures go before a refusal */
		tpool_drain(s);
		arc = uvki_AllocateMemory(d, &ai, &t->own);
	}
	if (arc == -DE_BUDGET) {   /* h22: refused like a shape the device lacks: the slot goes on (wire 0.9 NOTICE) */
		vkDestroyImage(d->dev, t->vk, NULL);
		free(t);
		o->refuse_why = UMTL_REFUSE_MEMORY;
		return -DE_NOTSUP;
	}
	if (arc || vkBindImageMemory(d->dev, t->vk, t->own, 0) != VK_SUCCESS)
		goto fail;
	t->poolable = 1;   /* h23 */
	t->key = key;
	t->bytes = mr.size;
reused:
	t->fmt = f;
	t->aspect = aspect;
	t->layers = layers;
	if (o->mem) {
		/* shared/managed: the guest's linear image, rows of bytes_per_row; copies need whole texels */
		if (o->bytes_per_image % o->bytes_per_row || o->bytes_per_row % o->fmt->bytes)
			goto unsup;
		if (make_ebuf(s, o->mem, o->offset, o->length, &t->lin))
			goto fail;
		if (t->lin.delta % 4 || t->lin.delta % o->fmt->bytes)
			goto unsup;
		t->lin_region = region_all(o, t);
		t->lin_bytes = o->length;
	}
	o->eng = t;
	return 0;
unsup:
	uvki_free_ebuf(d, &t->lin);
	tex_destroy_raw(d, t);
	free(t);
	tex_refused_log(d, o, f, UMTL_REFUSE_LAYOUT, NULL);
	o->refuse_why = UMTL_REFUSE_LAYOUT;
	return -DE_NOTSUP;
fail:
	uvki_free_ebuf(d, &t->lin);
	tex_destroy_raw(d, t);   /* h23: views too (a pooled texture has some) */
	free(t);
	return -DE_NOMEM;
}

static void e_destroy(void *e, struct umtl_obj *o)
{
	struct uvk_slot *s = e;
	if (!o->eng)
		return;
	struct garbage g = { 0 };
	if (o->type == UMTL_OBJ_LIBRARY || o->type == UMTL_OBJ_FUNCTION || o->type == UMTL_OBJ_RENDER_PSO ||
	    o->type == UMTL_OBJ_COMPUTE_PSO) {
		uvki_destroy_m3(s, o);
		return;
	}
	if (o->type == UMTL_OBJ_SAMPLER || o->type == UMTL_OBJ_TEXTURE)
		uvki_res_destroy(s, o);          /* unbind; its set-1 index and view go when its work retires */
	if (o->type == UMTL_OBJ_SAMPLER) {
		free(o->eng);
		o->eng = NULL;
		return;
	}
	if (o->type == UMTL_OBJ_BUFFER) {
		uvki_unbind(s, o);
		g.type = G_BUF;
		g.u.b = *(struct ebuf *)o->eng;
	} else {
		struct etex *t = o->eng;
		for (uint32_t i = 0; i < s->ndirty; i++)
			if (s->dirty[i] == t)
				s->dirty[i] = s->dirty[--s->ndirty];   /* destroyed before commit: no download */
		g.type = G_TEX;
		g.slot = s;   /* h23: whose pool */
		g.u.t = *t;
	}
	free(o->eng);
	o->eng = NULL;
	uvki_defer(s, g);
}

/* h19: a render-attachment view of t, cached in t (up to 4); *owned = 1: not cached, the caller defers its destroy */
static int att_view(struct uvk_dev *d, struct etex *t, VkImageViewType ty, VkImageAspectFlags asp, uint32_t level,
                    uint32_t slice, VkImageView *out, int *owned)
{
	uint32_t key = 1u | ((uint32_t)ty & 7u) << 1 | ((uint32_t)asp & 7u) << 4 | (level & 0xffu) << 8 | slice << 16;
	int cacheable = level < 256 && slice < 65536;
	for (uint32_t i = 0; cacheable && i < t->nav; i++)
		if (t->avk[i] == key) {
			*out = t->av[i];
			*owned = 0;
			return 0;
		}
	VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->vk, .viewType = ty,
	                              .format = t->fmt, .subresourceRange = { asp, level, 1, slice, 1 } };
	VkImageView v;
	if (uvki_CreateImageView(d, &vci, &v) != VK_SUCCESS)
		return -DE_NOMEM;
	*out = v;
	*owned = !(cacheable && t->nav < 4);
	if (!*owned) {
		t->av[t->nav] = v;
		t->avk[t->nav++] = key;
	}
	return 0;
}

/* ------------------------------------------------------------------ command buffers */
void uvki_barrier(VkCommandBuffer cb)
{
	VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
		.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL,
	                     0, NULL);
}

int uvki_use_mem(struct uvk_slot *s, struct uvk_mem *m)
{
	if (!m)
		return 0;
	if (m->revoked)
		return -DE_NOENT;
	if (m->cb_stamp != s->epoch) {
		m->cb_stamp = s->epoch;
		GROW(s->mems, s->nmems, s->capmems);
		s->mems[s->nmems++] = m;
	}
	return 0;
}

static VkBufferImageCopy region_all(const struct umtl_obj *o, const struct etex *t)
{
	VkBufferImageCopy r = { .bufferOffset = t->lin.delta, .bufferRowLength = o->bytes_per_row / o->fmt->bytes,
		.bufferImageHeight = (uint32_t)(o->bytes_per_image / o->bytes_per_row),
		.imageSubresource = { t->aspect, 0, 0, t->layers }, .imageExtent = { o->width, o->height, o->depth } };
	return r;
}

#ifndef METALD_TEX_ZERO_DEFAULT
#define METALD_TEX_ZERO_DEFAULT 1
#endif
/* h27: a private texture's memory is malloc'd by lavapipe or an earlier pooled texture's; cleared to 0 before
   its first read, as a new texture is on the Apple GPUs. Compressed formats are left (no clears of them). */
static void tex_zero(struct uvk_dev *d, VkCommandBuffer cb, struct etex *t)
{
	if (t->fmt >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && t->fmt <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK)
		return;
	VkImageSubresourceRange r = { t->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
	if (t->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
		VkClearColorValue c;
		memset(&c, 0, sizeof(c));
		vkCmdClearColorImage(cb, t->vk, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &r);
	} else {
		VkClearDepthStencilValue c = { 0.0f, 0 };
		vkCmdClearDepthStencilImage(cb, t->vk, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &r);
	}
	uvki_barrier(cb);
	__atomic_add_fetch(&d->tp_zeroed, 1, __ATOMIC_RELAXED);
}

/* first use of a texture in this CB: layout, and the guest's current linear contents into the shadow; recorded
   into cb (the open CB, or its prologue). h27: need_contents 2 is a render pass's DONTCARE load: no guest copy,
   but a private texture is zeroed like a read */
static int tex_prepare(struct uvk_slot *s, VkCommandBuffer cb, struct umtl_obj *o, int need_contents)
{
	struct etex *t = o->eng;
	if (!t)
		return -DE_NOENT;
	if (!t->inited) {
		VkImageMemoryBarrier ib = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0,
			.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
			.oldLayout = t->dmem ? VK_IMAGE_LAYOUT_PREINITIALIZED : VK_IMAGE_LAYOUT_UNDEFINED,
			.newLayout = VK_IMAGE_LAYOUT_GENERAL,
			.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.image = t->vk, .subresourceRange = { t->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS } };
		vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL,
		                     0, NULL, 1, &ib);
		t->inited = 1;
		if (METALD_TEX_ZERO_DEFAULT && need_contents && !t->dmem && !t->lin.vk)   /* h27 */
			tex_zero(s->d, cb, t);
	}
	if (need_contents == 2)
		need_contents = 0;
	if (t->dmem)
		return uvki_use_mem(s, t->dmem);
	if (t->lin.vk) {
		int rc = uvki_use_mem(s, t->lin.mem);
		if (rc)
			return rc;
		if (need_contents && t->up_stamp != s->epoch) {
			t->up_stamp = s->epoch;
			uvki_barrier(cb);
			VkBufferImageCopy r = region_all(o, t);
			vkCmdCopyBufferToImage(cb, t->lin.vk, t->vk, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
			if (s->h.st)
				s->h.st->gpu_copy_bytes += o->length;
		}
	}
	return 0;
}

void uvki_tex_wrote(struct uvk_slot *s, struct umtl_obj *o)
{
	struct etex *t = o->eng;
	if (!t->lin.vk || t->dirty)
		return;
	t->dirty = 1;
	GROW(s->dirty, s->ndirty, s->capdirty);
	s->dirty[s->ndirty++] = t;   /* e_destroy drops it from the list if the texture dies before the commit */
	t->up_stamp = s->epoch;   /* shadow is now newer than the guest copy */
}

static int e_cb_begin(void *e, uint32_t cb)
{
	(void)cb;
	struct uvk_slot *s = e;
	struct uvk_dev *d = s->d;
	uvk_collect(d);
	VkCommandBuffer c;
	if (s->nfree) {
		c = s->free_cb[--s->nfree];
		vkResetCommandBuffer(c, 0);
	} else {
		VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
			.commandPool = s->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
		if (vkAllocateCommandBuffers(d->dev, &ai, &c) != VK_SUCCESS)
			return -DE_NOMEM;
	}
	VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	                                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	vkBeginCommandBuffer(c, &bi);
	s->cur = c;
	s->pro = VK_NULL_HANDLE;
	s->gwrite = 0;
	s->epoch++;
	if (s->epoch == 0)
		s->epoch = 1;
	s->nmems = 0;
	s->ndirty = 0;
	return 0;
}

static int e_render_begin(void *e, const struct umtl_render_desc *rd)
{
	struct uvk_slot *s = e;
	struct uvk_dev *d = s->d;
	VkRenderingAttachmentInfo at[UMTL_MAX_COLOR];
	VkFormat pf[UMTL_MAX_COLOR];
	uint32_t npf = 0;
	memset(at, 0, sizeof(at));
	uvki_barrier(s->cur);
	for (uint32_t i = 0; i < rd->ncolor; i++) {
		at[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		struct umtl_obj *o = rd->color[i].tex;
		pf[i] = VK_FORMAT_UNDEFINED;
		if (!o) {
			at[i].imageView = VK_NULL_HANDLE;
			continue;
		}
		int need = rd->color[i].load == UMTL_LOAD_LOAD || o->layers > 1 || o->mips > 1 ? 1 :
		           rd->color[i].load == UMTL_LOAD_DONTCARE ? 2 : 0;   /* h27 */
		int rc = tex_prepare(s, s->cur, o, need);
		if (rc)
			return rc;
		struct etex *t = o->eng;
		pf[i] = t->fmt;
		npf = i + 1;
		VkImageView v;
		int owned;
		if (att_view(d, t, o->tex_type <= 1 ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D,
		             VK_IMAGE_ASPECT_COLOR_BIT, rd->color[i].level, rd->color[i].slice, &v, &owned))
			return -DE_NOMEM;
		if (owned) {
			struct garbage g = { .type = G_VIEW, .u.view = v };
			uvki_defer(s, g);
		}
		at[i].imageView = v;
		at[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
		at[i].loadOp = rd->color[i].load == UMTL_LOAD_LOAD ? VK_ATTACHMENT_LOAD_OP_LOAD :
		               rd->color[i].load == UMTL_LOAD_CLEAR ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		/* always stored: a pass may be ended and resumed for an upload a sampled texture needs (uvki_pass_break);
		   Metal's DontCare only allows dropping the contents, and the shadow is downloaded only after Store */
		at[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		int cls = uvki_fmt_class(o->fmt->mtl);
		for (int c = 0; c < 4; c++) {
			float v = rd->color[i].clear[c];   /* Metal's clear colour is doubles; integer formats take it as is */
			if (cls == 1)
				at[i].clearValue.color.uint32[c] = !(v > 0) ? 0 : v >= 4294967295.0f ? UINT32_MAX : (uint32_t)v;
			else if (cls == 2)
				at[i].clearValue.color.int32[c] = v != v ? 0 : v <= -2147483648.0f ? INT32_MIN :
					v >= 2147483647.0f ? INT32_MAX : (int32_t)v;
			else
				at[i].clearValue.color.float32[c] = v;
		}
		if (rd->color[i].store == UMTL_STORE_STORE || rd->color[i].load == UMTL_LOAD_CLEAR)
			uvki_tex_wrote(s, o);
	}
	/* 0.4: depth and stencil. Vulkan needs one view for both when both are used, so a combined texture serves both;
	   a pass with separate depth and stencil textures keeps the depth one (counted as a dropped stencil) */
	VkRenderingAttachmentInfo ds[2];
	VkFormat dsf[2] = { VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED };
	memset(ds, 0, sizeof(ds));
	for (int k = 0; k < 2; k++) {
		struct umtl_obj *o = k ? rd->stencil.tex : rd->depth.tex;
		uint32_t level = k ? rd->stencil.level : rd->depth.level, slice = k ? rd->stencil.slice : rd->depth.slice;
		uint32_t load = k ? rd->stencil.load : rd->depth.load, store = k ? rd->stencil.store : rd->depth.store;
		if (!o)
			continue;
		if (k && rd->depth.tex && rd->depth.tex != o) {
			if (s->h.st)
				s->h.st->draws_skipped++;   /* no counter of its own: the pass's stencil effects are lost */
			continue;
		}
		ds[k].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		if (k && rd->depth.tex == o) {
			ds[1].imageView = ds[0].imageView;
			dsf[1] = dsf[0];
		} else {
			int need = load == UMTL_LOAD_LOAD || o->layers > 1 || o->mips > 1 ? 1 :
			           load == UMTL_LOAD_DONTCARE ? 2 : 0;   /* h27 */
			int rc = tex_prepare(s, s->cur, o, need);
			if (rc)
				return rc;
			struct etex *t = o->eng;
			VkImageView v;
			int owned;
			if (att_view(d, t, VK_IMAGE_VIEW_TYPE_2D, t->aspect, level, slice, &v, &owned))
				return -DE_NOMEM;
			if (owned) {
				struct garbage g = { .type = G_VIEW, .u.view = v };
				uvki_defer(s, g);
			}
			ds[k].imageView = v;
			dsf[k] = t->fmt;
		}
		ds[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
		ds[k].loadOp = load == UMTL_LOAD_LOAD ? VK_ATTACHMENT_LOAD_OP_LOAD :
		               load == UMTL_LOAD_CLEAR ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		ds[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;   /* as for color: the pass may be ended and resumed */
		ds[k].clearValue.depthStencil.depth = rd->depth.clear_depth;
		ds[k].clearValue.depthStencil.stencil = rd->stencil.clear_stencil;
		if (store == UMTL_STORE_STORE || load == UMTL_LOAD_CLEAR)
			uvki_tex_wrote(s, o);
	}
	VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { rd->width, rd->height } },
		.layerCount = 1, .colorAttachmentCount = npf, .pColorAttachments = at,   /* trailing unused trimmed */
		.pDepthAttachment = ds[0].imageView ? &ds[0] : NULL, .pStencilAttachment = ds[1].imageView ? &ds[1] : NULL };
	vkCmdBeginRendering(s->cur, &ri);
	s->in_rp = 1;
	memcpy(s->rp_at, at, sizeof(at));
	s->rp_nat = npf;
	memcpy(s->rp_ds, ds, sizeof(ds));
	s->rp_area = ri.renderArea;
	uvki_pass_begin(s, pf, npf, dsf[0], dsf[1], rd->width, rd->height);
	return 0;
}

/* the open CB's prologue: a second command buffer submitted just before it (same vkQueueSubmit), for uploads a
   sampled texture needs inside a render pass, so the pass is not ended and resumed */
static int pro_get(struct uvk_slot *s, VkCommandBuffer *out)
{
	if (!s->pro) {
		VkCommandBuffer c;
		if (s->nfree) {
			c = s->free_cb[--s->nfree];
			vkResetCommandBuffer(c, 0);
		} else {
			VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
				.commandPool = s->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
			if (vkAllocateCommandBuffers(s->d->dev, &ai, &c) != VK_SUCCESS)
				return -DE_NOMEM;
		}
		VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		                                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
		vkBeginCommandBuffer(c, &bi);
		uvki_barrier(c);   /* after everything submitted before (an earlier CB's shadow download) */
		s->pro = c;
	}
	*out = s->pro;
	return 0;
}

int uvki_tex_sample_prep(struct uvk_slot *s, struct umtl_obj *o)
{
	struct etex *t = o->eng;
	if (!t)
		return -DE_NOENT;
	int need = !t->inited || (t->lin.vk && t->up_stamp != s->epoch);
	if (!need)
		return uvki_use_mem(s, t->dmem ? t->dmem : t->lin.mem);   /* NULL: nothing to track */
	if (s->in_rp && !s->gwrite) {
		/* Nothing earlier in this CB wrote guest memory (no blit into a buffer, no shader with a written buffer),
		   so the guest contents at the start of the CB are the ones this draw must see: upload in the prologue.
		   The texture was not written by this CB either (that sets up_stamp), so no command before reads it. */
		VkCommandBuffer pc;
		int rc = pro_get(s, &pc);
		if (rc)
			return rc;
		return tex_prepare(s, pc, o, 1);
	}
	if (s->in_rp)
		vkCmdEndRendering(s->cur);
	int rc = tex_prepare(s, s->cur, o, 1);
	uvki_barrier(s->cur);
	if (s->in_rp) {
		for (uint32_t i = 0; i < s->rp_nat; i++)
			if (s->rp_at[i].imageView)
				s->rp_at[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;   /* resume: keep what the pass drew so far */
		for (int k = 0; k < 2; k++)
			s->rp_ds[k].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = s->rp_area, .layerCount = 1,
		                       .colorAttachmentCount = s->rp_nat, .pColorAttachments = s->rp_at,
		                       .pDepthAttachment = s->rp_ds[0].imageView ? &s->rp_ds[0] : NULL,
		                       .pStencilAttachment = s->rp_ds[1].imageView ? &s->rp_ds[1] : NULL };
		vkCmdBeginRendering(s->cur, &ri);
		s->dyn_dirty = 1;
		if (s->h.st)
			s->h.st->pass_breaks++;
	}
	return rc;
}

/* 0.5: a compute pass: everything before it is visible to its dispatches; each dispatch ends in a barrier
   (uvki_dispatch: Metal's serial dispatches), and so does the pass for what follows it */
static int e_compute_begin(void *e)
{
	struct uvk_slot *s = e;
	uvki_barrier(s->cur);
	uvki_cpass_begin(s);
	return 0;
}

static int e_compute_end(void *e)
{
	struct uvk_slot *s = e;
	uvki_barrier(s->cur);
	s->in_cp = 0;
	s->cpso = NULL;
	return 0;
}

static int e_render_end(void *e)
{
	struct uvk_slot *s = e;
	vkCmdEndRendering(s->cur);
	s->in_rp = 0;
	return 0;
}

int uvki_buf_use(struct uvk_slot *s, struct umtl_obj *o, struct ebuf **out)
{
	struct ebuf *b = o->eng;
	if (!b)
		return -DE_NOENT;
	*out = b;
	return uvki_use_mem(s, b->mem);
}

static int e_copy_buffer(void *e, struct umtl_obj *src, uint64_t so, struct umtl_obj *dst, uint64_t dof, uint64_t n)
{
	struct uvk_slot *s = e;
	struct ebuf *a, *b;
	int rc = uvki_buf_use(s, src, &a);
	if (!rc)
		rc = uvki_buf_use(s, dst, &b);
	if (rc)
		return rc;
	uvki_barrier(s->cur);
	s->gwrite = 1;
	VkBufferCopy r = { a->delta + so, b->delta + dof, n };
	vkCmdCopyBuffer(s->cur, a->vk, b->vk, 1, &r);
	return 0;
}

static int e_copy_tex_buf(void *e, int to_buffer, struct umtl_obj *tex, uint32_t level, uint32_t slice,
                          const uint32_t org[3], const uint32_t ext[3], struct umtl_obj *buf, uint64_t off,
                          uint32_t bpr, uint32_t bpi)
{
	struct uvk_slot *s = e;
	struct ebuf *b;
	int rc = uvki_buf_use(s, buf, &b);
	if (rc)
		return rc;
	uint32_t tb = tex->fmt->bytes;
	uint64_t bo = b->delta + off;
	if (bo % 4 || bo % tb || bpr % tb || (bpi && bpi % bpr))
		return -DE_NOTSUP;
	/* reading the texture, or writing only part of it: the shadow needs the guest contents first */
	rc = tex_prepare(s, s->cur, tex, 1);
	if (rc)
		return rc;
	struct etex *t = tex->eng;
	uvki_barrier(s->cur);
	int is3d = tex->tex_type == 7;
	VkBufferImageCopy r = { .bufferOffset = bo, .bufferRowLength = bpr / tb, .bufferImageHeight = bpi ? bpi / bpr : 0,
		.imageSubresource = { t->aspect, level, is3d ? 0 : slice, 1 },
		.imageOffset = { (int32_t)org[0], (int32_t)org[1], (int32_t)org[2] }, .imageExtent = { ext[0], ext[1], ext[2] } };
	if (to_buffer) {
		vkCmdCopyImageToBuffer(s->cur, t->vk, VK_IMAGE_LAYOUT_GENERAL, b->vk, 1, &r);
		s->gwrite = 1;
	} else {
		vkCmdCopyBufferToImage(s->cur, b->vk, t->vk, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
		uvki_tex_wrote(s, tex);
	}
	return 0;
}

static int e_fill_buffer(void *e, struct umtl_obj *buf, uint64_t off, uint64_t n, uint8_t v)
{
	struct uvk_slot *s = e;
	struct ebuf *b;
	int rc = uvki_buf_use(s, buf, &b);
	if (rc)
		return rc;
	uint64_t bo = b->delta + off;
	if (bo % 4 || n % 4)
		return -DE_NOTSUP;   /* Metal on macOS requires 4-byte multiples here too (Apple docs; inferred) */
	uvki_barrier(s->cur);
	s->gwrite = 1;
	vkCmdFillBuffer(s->cur, b->vk, bo, n, 0x01010101u * v);
	return 0;
}

static int e_sync_resource(void *e, struct umtl_obj *o)
{
	(void)e; (void)o;
	return 0;   /* managed == coherent here: guest memory is imported, shadows are written back at commit */
}

static void abandon_cb(struct uvk_slot *s)
{
	struct uvk_dev *d = s->d;
	vkEndCommandBuffer(s->cur);
	if (s->pro) {
		vkEndCommandBuffer(s->pro);
		struct garbage gp = { .type = G_CB, .u.cb = s->pro, .slot = s, .value = d->submitted };
		GROW(d->g, d->ng, d->capg);
		d->g[d->ng++] = gp;
		s->pro = VK_NULL_HANDLE;
	}
	uvki_arena_retire(s, d->submitted);
	struct garbage g = { .type = G_CB, .u.cb = s->cur, .slot = s, .value = d->submitted };
	s->cur = NULL;
	for (uint32_t i = 0; i < s->ncbg; i++) {
		s->cbg[i].value = d->submitted;
		GROW(d->g, d->ng, d->capg);
		d->g[d->ng++] = s->cbg[i];
	}
	s->ncbg = 0;
	GROW(d->g, d->ng, d->capg);
	d->g[d->ng++] = g;
	for (uint32_t i = 0; i < s->ndirty; i++)
		s->dirty[i]->dirty = 0;
	s->ndirty = 0;
}

static int e_cb_commit(void *e, uint32_t cb, uint32_t fence_index, uint64_t value);

const struct umtl_engine_ops uvk_engine_ops = {
	.buffer_create = e_buffer_create, .texture_create = e_texture_create, .destroy = e_destroy,
	.cb_begin = e_cb_begin, .cb_commit = e_cb_commit, .render_begin = e_render_begin, .render_end = e_render_end,
	.copy_buffer = e_copy_buffer, .copy_tex_buf = e_copy_tex_buf, .fill_buffer = e_fill_buffer,
	.sync_resource = e_sync_resource,
	.library_create = uvki_library_create, .function_create = uvki_function_create,
	.render_pso_create = uvki_render_pso_create, .set_render_pso = uvki_set_render_pso,
	.set_buffer = uvki_set_buffer, .set_bytes = uvki_set_bytes, .set_viewport = uvki_set_viewport,
	.set_scissor = uvki_set_scissor, .set_raster = uvki_set_raster, .draw = uvki_draw,
	.sampler_create = uvki_sampler_create, .set_texture = uvki_set_texture, .set_sampler = uvki_set_sampler,
	.draw_indexed = uvki_draw_indexed, .set_depth_stencil = uvki_set_depth_stencil,
	.compute_pso_create = uvki_compute_pso_create, .compute_begin = e_compute_begin, .compute_end = e_compute_end,
	.set_compute_pso = uvki_set_compute_pso, .dispatch = uvki_dispatch,
	.stitched_library_create = uvki_stitched_library_create,
};

static int e_cb_commit(void *e, uint32_t cb, uint32_t fence_index, uint64_t value)
{
	(void)cb;
	struct uvk_slot *s = e;
	struct uvk_dev *d = s->d;
	for (uint32_t i = 0; i < s->nmems; i++)
		if (s->mems[i]->revoked) {   /* memory released under an open command buffer: never submit it */
			abandon_cb(s);
			return -DE_NOENT;
		}
	for (uint32_t i = 0; i < s->ndirty; i++) {
		struct etex *t = s->dirty[i];
		uvki_barrier(s->cur);
		vkCmdCopyImageToBuffer(s->cur, t->vk, VK_IMAGE_LAYOUT_GENERAL, t->lin.vk, 1, &t->lin_region);
		if (s->h.st)
			s->h.st->gpu_copy_bytes += t->lin_bytes;
		t->dirty = 0;
	}
	s->ndirty = 0;
	uvki_barrier(s->cur);
	if (vkEndCommandBuffer(s->cur) != VK_SUCCESS) {
		abandon_cb(s);
		return -DE_NOMEM;
	}
	VkCommandBuffer cbs[2] = { s->pro, s->cur };
	uint32_t ncb = 1;
	if (s->pro) {
		uvki_barrier(s->pro);   /* the uploads before every command of the CB */
		if (vkEndCommandBuffer(s->pro) != VK_SUCCESS) {
			abandon_cb(s);
			return -DE_NOMEM;
		}
		ncb = 2;
	}
	uint64_t v = d->submitted + 1;
	VkTimelineSemaphoreSubmitInfo ts = { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
	                                     .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &v };
	VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &ts, .commandBufferCount = ncb,
	                    .pCommandBuffers = s->pro ? cbs : &s->cur, .signalSemaphoreCount = 1,
	                    .pSignalSemaphores = &d->tl };
	pthread_mutex_lock(&d->lk);
	while (d->npend == d->cappend) {   /* bounded in-flight work: back-pressure the ring */
		pthread_mutex_unlock(&d->lk);
		wait_processed(d, d->pend[d->head].value);
		pthread_mutex_lock(&d->lk);
	}
	VkResult r = vkQueueSubmit(d->q, 1, &si, VK_NULL_HANDLE);
	if (r != VK_SUCCESS) {
		pthread_mutex_unlock(&d->lk);
		abandon_cb(s);
		return -DE_IO;
	}
	d->submitted = v;
	for (uint32_t i = 0; i < s->nmems; i++)   /* h28: what a release of each must wait for */
		__atomic_store_n(&s->mems[i]->last_sub, v, __ATOMIC_RELEASE);
	struct pending p = { .value = v, .t_submit = uvki_now_ns(), .slot = s, .fence_index = fence_index,
	                     .fence_value = value, .ahead = d->npend };
	{                                /* h18: kept for the slow-command-buffer log */
		p.prof = malloc(sizeof(*p.prof));
		if (p.prof)
			*p.prof = s->prof;
		else if (s->prof.room_kib)
			uvki_room_release(d, s->prof.room_kib);   /* h30 */
	}
	memset(&s->prof, 0, sizeof(s->prof));
	d->pend[(d->head + d->npend) % d->cappend] = p;
	__atomic_store_n(&d->npend, d->npend + 1, __ATOMIC_RELAXED);   /* under lk; see completer */
	pthread_cond_broadcast(&d->cv);
	pthread_mutex_unlock(&d->lk);
	s->last_value = v;
	uvki_arena_retire(s, v);
	struct garbage g = { .type = G_CB, .u.cb = s->cur, .slot = s, .value = v };
	s->cur = NULL;
	if (s->pro) {
		struct garbage gp = { .type = G_CB, .u.cb = s->pro, .slot = s, .value = v };
		GROW(d->g, d->ng, d->capg);
		d->g[d->ng++] = gp;
		s->pro = VK_NULL_HANDLE;
	}
	for (uint32_t i = 0; i < s->ncbg; i++) {
		s->cbg[i].value = v;
		GROW(d->g, d->ng, d->capg);
		d->g[d->ng++] = s->cbg[i];
	}
	s->ncbg = 0;
	GROW(d->g, d->ng, d->capg);
	d->g[d->ng++] = g;
	return 0;
}

/* ------------------------------------------------------------------ warm-up (before the sandbox) */
int uvk_warmup(struct uvk_dev *d)
{
	static uint8_t mem[65536] __attribute__((aligned(65536)));
	struct uvk_mem *m;
	int rc = uvk_mem_import(d, mem, sizeof(mem), 0, &m);
	if (rc)
		return rc;
	struct uvk_slot_hooks h = { 0 };
	struct uvk_slot *s = uvk_slot_create(d, &h);
	if (!s) {
		uvk_mem_release(d, m);
		return -DE_NOMEM;
	}
	static const struct umtl_pixfmt bgra = { 80, 4, 0, 1 };
	struct umtl_obj tex = { .handle = 1, .type = UMTL_OBJ_TEXTURE, .storage = UMTL_STORAGE_PRIVATE, .tex_type = 2,
		.width = 64, .height = 64, .depth = 1, .mips = 1, .layers = 1, .samples = 1,
		.usage = UMTL_USAGE_RENDER_TARGET | UMTL_USAGE_SHADER_READ, .fmt = &bgra };
	rc = e_texture_create(s, &tex);
	if (!rc) {
		struct ebuf b;
		/* no mem_get hook in warm-up: bind the probe buffer by hand */
		memset(&b, 0, sizeof(b));
		VkExternalMemoryBufferCreateInfo xb = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
		                                        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
		VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &xb, .size = 64 * 64 * 4,
		                           .usage = d->buf_usage };
		vkCreateBuffer(d->dev, &bci, NULL, &b.vk);
		vkBindBufferMemory(d->dev, b.vk, m->vk, 0);
		struct umtl_obj bo = { .handle = 2, .type = UMTL_OBJ_BUFFER, .eng = &b };
		struct umtl_render_desc rd = { .ncolor = 1, .width = 64, .height = 64 };
		rd.color[0].tex = &tex;
		rd.color[0].load = UMTL_LOAD_CLEAR;
		rd.color[0].store = UMTL_STORE_STORE;
		rd.color[0].clear[0] = 1.0f;
		rd.color[0].clear[3] = 1.0f;
		const uint32_t org[3] = { 0, 0, 0 }, ext[3] = { 64, 64, 1 };
		rc = e_cb_begin(s, 1);
		if (!rc) rc = e_render_begin(s, &rd);
		if (!rc && d->shader_ok) rc = uvki_warm_pipeline(s);   /* JIT and pipeline paths before the sandbox */
		if (!rc) rc = e_render_end(s);
		if (!rc) rc = e_copy_tex_buf(s, 1, &tex, 0, 0, org, ext, &bo, 0, 256, 0);
		if (!rc) rc = e_cb_commit(s, 1, 0, 1);
		wait_processed(d, d->submitted);
		if (!rc && !(mem[2] == 255 && mem[3] == 255))   /* BGRA8: R (byte 2) and A (byte 3) */
			rc = -DE_IO;
		if (!rc && d->shader_ok) {   /* the built-in pipeline drew a green point at the centre */
			int green = 0;
			for (uint32_t k = 0; k < 64 * 64 && !green; k++)
				green = mem[4 * k + 1] == 255 && mem[4 * k + 2] == 0;
			if (!green)
				rc = -DE_IO;
		}
		vkDestroyBuffer(d->dev, b.vk, NULL);
		e_destroy(s, &tex);
	}
	uvk_slot_destroy(s);
	uvk_mem_release(d, m);
	uvk_collect(d);
	return rc;
}

void uvk_set_xlat(struct uvk_dev *d, struct uxl *x)
{
	d->xlat = x;
	if (!x)
		return;
	/* the translator's profile gets this device's depth/stencil attachment formats (umtl_xlat.h) */
	static const VkFormat dsfmt[] = { VK_FORMAT_D16_UNORM, VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D32_SFLOAT,
		VK_FORMAT_S8_UINT, VK_FORMAT_D16_UNORM_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT };
	uint32_t vk[7], ft[7], n = 0;
	for (unsigned i = 0; i < sizeof(dsfmt) / sizeof(dsfmt[0]); i++) {
		VkFormatProperties fp;
		vkGetPhysicalDeviceFormatProperties(d->phys, dsfmt[i], &fp);
		if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
			vk[n] = (uint32_t)dsfmt[i];
			ft[n++] = (uint32_t)fp.optimalTilingFeatures;
		}
	}
	char msg[224];
	int rc = n ? uxl_device_formats(x, vk, ft, n, msg, sizeof(msg)) : 0;
	fprintf(stderr, "metald: %s (%d)\n", n ? msg : "no depth/stencil attachment format", rc);
}

int uvk_shader_status(struct uvk_dev *d, const char **why)
{
	*why = d->shader_ok ? NULL : d->shader_why;
	return d->shader_ok;
}

/* ------------------------------------------------------------------ h29: first-draw warm-up */
/* lavapipe compiles a pipeline's fragment variant at its first draw, inside the queue lock every submit holds (CA's
   generic uber-shader: 9-12 s, every slot stalled). Such a pipeline is built again here on a private VkDevice (its
   own queue and lock) by one SCHED_IDLE thread and drawn once with dummy resources, so the driver's disk cache has
   the variant when the guest's first draw needs it. Nothing waits for this. See tools/h15/edit24.py. */
#define JW_MAX   8u                  /* warm-ups per boot */
#define JW_EV    16u
#define JW_DUMMY (1u << 20)          /* the zeroed buffer every buffer slot of a warm-up draw reads */
#define JW_SLOW_NS 1000000000ull     /* a warm-up draw this long compiled (shorter: the cache had it, or small) */
#define JW_IDLE_MS 2000u             /* no new work this long after a warm-up: the private device is destroyed */
#define JW_NEED_KIB (288u << 10)     /* address space a warm-up holds until then (JIT transient in malloc arenas,
                                        the private instance; g37-h29) */
#define JW_WAIT_MS 60000u            /* a warm-up waits this long for that room, then is skipped */
enum { JW_QUEUED = 1, JW_RUNNING, JW_DONE, JW_FAILED, JW_SKIPPED };
static const char *const jw_sname[] = { "not offered", "queued", "running", "done", "failed", "skipped" };

struct jwjob {
	struct jwjob *next;
	uint32_t k, pk;                  /* its table entry, its pipeline's p: hash */
	struct umtl_pso_desc md;         /* vfn, ffn, links cleared */
	uint32_t vs_len, fs_len, meta_len;
	uint8_t *vs, *fs;
	char *meta;
	char ids[96];
	uint64_t t_q;
};

struct jw {
	pthread_t thr;
	int thr_on;
	pthread_mutex_t lk;
	pthread_cond_t cv;
	struct uvk_dev *wd;              /* the private device (NULL: none) */
	char match[64];
	const char *why;
	int ready, stop, busy, full_logged;
	int retired, retired_logged;      /* the private device was destroyed when idle */
	uint32_t min_bytes;
	struct jwjob *todo, **tail;
	uint32_t n;                      /* pipelines offered (table entries) */
	struct { uint32_t pk; int state, drawn; } e[JW_MAX];
	char ev[JW_EV][448];
	uint32_t nev, ev_lost;
	uint32_t done, failed, skipped;
};

static void jw_ev(struct jw *w, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void jw_ev(struct jw *w, const char *fmt, ...)   /* w->lk held */
{
	if (w->nev == JW_EV) {
		w->ev_lost++;
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(w->ev[w->nev++], sizeof(w->ev[0]), fmt, ap);
	va_end(ap);
}

static void jw_free(struct jwjob *j)
{
	if (!j)
		return;
	free(j->vs);
	free(j->fs);
	free(j->meta);
	free(j);
}

static int jw_tex(struct uvk_slot *s, struct umtl_obj *t, uint32_t handle, uint32_t pf, char *why, size_t cap)
{
	const struct umtl_pixfmt *f = umtl_pixfmt(pf);
	if (!f) {
		snprintf(why, cap, "attachment pixel format %u unknown", pf);
		return 1;
	}
	*t = (struct umtl_obj){ .handle = handle, .type = UMTL_OBJ_TEXTURE, .storage = UMTL_STORAGE_PRIVATE, .tex_type = 2,
		.width = 16, .height = 16, .depth = 1, .mips = 1, .layers = 1, .samples = 1,
		.usage = UMTL_USAGE_RENDER_TARGET, .fmt = f };
	int rc = e_texture_create(s, t);
	if (rc) {
		snprintf(why, cap, "attachment texture (pixel format %u): %d", pf, rc);
		t->eng = NULL;
	}
	return rc;
}

/* one warm-up draw of j on device x (the private one; the self-test also uses the main one): 16x16 attachments of
   the pipeline's formats, a dummy buffer of dummy bytes (zeroed, x's own memory) at every buffer slot. bns: the
   VkPipeline build, dns: the command buffer from commit to done (the variant's compile, if any). 0, 1 (why), <0 */
static int jw_run(struct uvk_dev *x, const struct jwjob *j, uint64_t dummy, uint64_t *bns, uint64_t *dns, char *why,
                  size_t cap)
{
	*bns = *dns = 0;
	struct uvk_slot_hooks h = { 0 };
	struct uvk_slot *s = uvk_slot_create(x, &h);
	if (!s) {
		snprintf(why, cap, "no slot on the device");
		return -DE_NOMEM;
	}
	struct umtl_obj tex[UMTL_MAX_COLOR + 2];
	memset(tex, 0, sizeof(tex));
	uint32_t nt = 0;
	int rc = 0;
	struct umtl_render_desc rd;
	memset(&rd, 0, sizeof(rd));
	rd.width = rd.height = 16;
	for (uint32_t i = 0; i < j->md.ncolor && i < UMTL_MAX_COLOR && !rc; i++) {
		uint32_t pf = j->md.color[i].pixel_format;
		if (!pf)
			continue;
		rc = jw_tex(s, &tex[nt], 10 + nt, pf, why, cap);
		if (rc)
			break;
		rd.color[i].tex = &tex[nt++];
		rd.color[i].load = UMTL_LOAD_CLEAR;
		rd.color[i].store = UMTL_STORE_DONTCARE;
		rd.ncolor = i + 1;
	}
	if (!rc && j->md.depth_format) {
		rc = jw_tex(s, &tex[nt], 10 + nt, j->md.depth_format, why, cap);
		if (!rc) {
			rd.depth.tex = &tex[nt++];
			rd.depth.load = UMTL_LOAD_CLEAR;
			rd.depth.clear_depth = 1.0f;
		}
	}
	if (!rc && j->md.stencil_format) {
		if (j->md.stencil_format == j->md.depth_format) {
			rd.stencil.tex = rd.depth.tex;
		} else {
			rc = jw_tex(s, &tex[nt], 10 + nt, j->md.stencil_format, why, cap);
			if (!rc)
				rd.stencil.tex = &tex[nt++];
		}
		rd.stencil.load = UMTL_LOAD_CLEAR;
	}
	struct ebuf eb;
	memset(&eb, 0, sizeof(eb));
	void *map = NULL;
	if (!rc) {
		rc = uvki_host_buffer(x, dummy, &eb.vk, &eb.own, &map, &eb.addr);
		if (rc)
			snprintf(why, cap, "dummy buffer: %d", rc);
		else
			memset(map, 0, dummy);
	}
	struct umtl_obj bo = { .handle = 2, .type = UMTL_OBJ_BUFFER, .eng = &eb, .length = dummy };
	int began = 0, in_pass = 0;
	if (!rc) {
		rc = e_cb_begin(s, 1);
		began = !rc;
	}
	if (!rc) {
		rc = e_render_begin(s, &rd);
		in_pass = !rc;
	}
	if (!rc)
		rc = uvki_jw_draw(s, &j->md, (const uint32_t *)(void *)j->vs, j->vs_len, (const uint32_t *)(void *)j->fs,
		                  j->fs_len, j->meta, j->meta_len, j->pk, &bo, bns, why, cap);
	if (in_pass) {
		int r = e_render_end(s);
		if (!rc && r)
			rc = r;
	}
	uint64_t t1 = uvki_now_ns();
	if (began) {
		int r = e_cb_commit(s, 1, 0, 1);
		if (!rc && r) {
			snprintf(why, cap, "commit: %d", r);
			rc = r;
		}
	}
	wait_processed(x, x->submitted);
	*dns = uvki_now_ns() - t1;
	if (eb.vk)
		vkDestroyBuffer(x->dev, eb.vk, NULL);
	uvki_FreeMemory(x, eb.own);
	for (uint32_t i = 0; i < nt; i++)
		if (tex[i].eng)
			e_destroy(s, &tex[i]);
	uvk_slot_destroy(s);
	uvk_collect(x);
	return rc;
}

static void jw_one(struct uvk_dev *d, struct jw *w, struct jwjob *j)
{
	pthread_mutex_lock(&w->lk);
	if (w->e[j->k].drawn) {
		w->e[j->k].state = JW_SKIPPED;
		w->skipped++;
		jw_ev(w, "first-draw warm-up p:%08x%s: skipped, the guest drew it first (%.0f ms after it was queued)", j->pk,
		      j->ids, (double)(uvki_now_ns() - j->t_q) / 1e6);
		pthread_mutex_unlock(&w->lk);
		return;
	}
	pthread_mutex_unlock(&w->lk);
	long vk = -1;
	uint64_t lim = 0, tw = uvki_now_ns();
	int room = uvki_pso_mem_room(d, JW_NEED_KIB, &vk, &lim);
	pthread_mutex_lock(&w->lk);
	while (!room && !w->stop && !w->e[j->k].drawn && uvki_now_ns() - tw < JW_WAIT_MS * 1000000ull) {
		struct timespec ts;   /* waits QUEUED: a guest draw meanwhile compiles as without warm-ups */
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += 1;
		pthread_cond_timedwait(&w->cv, &w->lk, &ts);
		pthread_mutex_unlock(&w->lk);
		room = uvki_pso_mem_room(d, JW_NEED_KIB, &vk, &lim);
		pthread_mutex_lock(&w->lk);
	}
	if (!room || w->stop || w->e[j->k].drawn) {
		w->e[j->k].state = JW_SKIPPED;
		w->skipped++;
		jw_ev(w, "first-draw warm-up p:%08x%s: skipped after %.0f s, %s: VmData %ld MiB, RLIMIT_DATA %llu MiB (a "
		      "warm-up needs %u MiB above the pipeline workers' 160 MiB)", j->pk, j->ids,
		      (double)(uvki_now_ns() - tw) / 1e9, w->e[j->k].drawn ? "the guest drew it while it waited for memory"
		      : w->stop ? "metald is stopping" : "no memory room", vk >> 10, (unsigned long long)(lim >> 10),
		      JW_NEED_KIB >> 10);
		pthread_mutex_unlock(&w->lk);
		return;
	}
	w->e[j->k].state = JW_RUNNING;
	pthread_mutex_unlock(&w->lk);
	uint64_t t0 = uvki_now_ns();
	long a0 = d->anon_kib ? d->anon_kib() : -1;
	char why[224] = "";
	uint64_t bns = 0, dns = 0;
	int rc = jw_run(w->wd, j, JW_DUMMY, &bns, &dns, why, sizeof(why));
	uint64_t freed = 0;
	uint32_t kept = 0;
	uvk_pso_settle(w->wd, UINT64_MAX >> 1, &freed, &kept);   /* its VkPipeline is not kept idle there */
	/* lavapipe frees destroyed VkPipelines at the end of a submit: an empty one, so its NIR and code go now */
	VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
	pthread_mutex_lock(&w->wd->lk);
	VkResult vr = vkQueueSubmit(w->wd->q, 1, &si, VK_NULL_HANDLE);
	pthread_mutex_unlock(&w->wd->lk);
	if (vr == VK_SUCCESS)
		vkQueueWaitIdle(w->wd->q);
	long a1 = d->anon_kib ? d->anon_kib() : -1;
	pthread_mutex_lock(&w->lk);
	w->e[j->k].state = rc ? JW_FAILED : JW_DONE;
	if (rc) {
		w->failed++;
		jw_ev(w, "first-draw warm-up p:%08x%s: failed after %.0f ms: %s (%d)", j->pk, j->ids,
		      (double)(uvki_now_ns() - t0) / 1e6, why[0] ? why : "?", rc);
	} else {
		w->done++;
		jw_ev(w, "first-draw warm-up p:%08x%s (fragment SPIR-V %u KiB): VkPipeline %.0f ms, draw %.0f ms on the "
		      "private device (%s), started %.0f ms after it was queued; anon RSS %+ld MiB across it%s", j->pk, j->ids,
		      j->fs_len >> 10, (double)bns / 1e6, (double)dns / 1e6,
		      dns >= JW_SLOW_NS ? "compiled: in the driver's disk cache now" : "short: the cache had it, or small",
		      (double)(t0 - j->t_q) / 1e6, a0 >= 0 && a1 >= 0 ? (a1 - a0) >> 10 : 0L,
		      w->e[j->k].drawn ? "; the guest drew it meanwhile" : "");
	}
	pthread_mutex_unlock(&w->lk);
}

static void *jw_main(void *arg)
{
	struct uvk_dev *d = arg;
	struct jw *w = d->jw;
	uvki_bg = 1;
	struct sched_param sp = { .sched_priority = 0 };
	const char *why = NULL;
	struct uvk_dev *wd = NULL;
	/* this thread only (Linux); the threads the driver makes for the private device inherit it */
	if (sched_setscheduler(0, SCHED_IDLE, &sp))
		why = "no idle-priority thread";
	else if (dev_create(w->match[0] ? w->match : NULL, 0, &wd, NULL, &why, d))
		wd = NULL;
	else if (!wd->shader_ok) {
		why = "the private device cannot run translated pipelines";
		uvk_destroy(wd);
		wd = NULL;
	}
	pthread_mutex_lock(&w->lk);
	w->wd = wd;
	w->why = why;
	w->ready = 1;
	pthread_cond_broadcast(&w->cv);
	int idle = 0;               /* a warm-up ran: the private device is destroyed at dl if nothing new comes */
	struct timespec dl = { 0, 0 };
	while (wd) {
		int r = 0;
		while (!w->todo && !w->stop && !r)
			r = idle ? pthread_cond_timedwait(&w->cv, &w->lk, &dl) : pthread_cond_wait(&w->cv, &w->lk);
		if (w->stop)
			break;
		if (!w->todo) {   /* idle: what the device holds after a compile (LLVM, its arena) goes back */
			w->wd = NULL;
			w->retired = 1;
			pthread_mutex_unlock(&w->lk);
			long a0 = d->anon_kib ? d->anon_kib() : -1;
			uvk_destroy(wd);
			wd = NULL;
			malloc_trim(0);
			long a1 = d->anon_kib ? d->anon_kib() : -1;
			pthread_mutex_lock(&w->lk);
			jw_ev(w, "first-draw warm-up: private device destroyed after %u s without new work, anon RSS %+ld MiB; "
			      "pipelines offered from now on compile at their first draw, as without warm-ups", JW_IDLE_MS / 1000,
			      a0 >= 0 && a1 >= 0 ? (a1 - a0) >> 10 : 0L);
			pthread_cond_broadcast(&w->cv);
			break;
		}
		struct jwjob *j = w->todo;
		w->todo = j->next;
		if (!w->todo)
			w->tail = &w->todo;
		w->busy = 1;
		pthread_mutex_unlock(&w->lk);
		jw_one(d, w, j);
		jw_free(j);
		pthread_mutex_lock(&w->lk);
		w->busy = 0;
		clock_gettime(CLOCK_REALTIME, &dl);   /* the condition variable's clock */
		dl.tv_sec += JW_IDLE_MS / 1000;
		idle = 1;
		pthread_cond_broadcast(&w->cv);
	}
	pthread_mutex_unlock(&w->lk);
	return NULL;
}

int uvk_jw_start(struct uvk_dev *d, const char *match, uint32_t min_bytes, uint32_t wait_ms, const char **why)
{
	*why = NULL;
	if (d->jw)
		return 0;
	struct jw *w = calloc(1, sizeof(*w));
	if (!w) {
		*why = "out of memory";
		return -DE_NOMEM;
	}
	pthread_mutex_init(&w->lk, NULL);
	pthread_cond_init(&w->cv, NULL);
	w->tail = &w->todo;
	w->min_bytes = min_bytes ? min_bytes : 1;
	snprintf(w->match, sizeof(w->match), "%s", match ? match : "");
	d->jw = w;
	if (pthread_create(&w->thr, NULL, jw_main, d)) {
		d->jw = NULL;
		free(w);
		*why = "no thread";
		return -DE_NOMEM;
	}
	w->thr_on = 1;
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	uint64_t ns = (uint64_t)ts.tv_nsec + (uint64_t)wait_ms * 1000000ull;
	ts.tv_sec += (time_t)(ns / 1000000000ull);
	ts.tv_nsec = (long)(ns % 1000000000ull);
	pthread_mutex_lock(&w->lk);
	int r = 0;
	while (!w->ready && !r)
		r = pthread_cond_timedwait(&w->cv, &w->lk, &ts);
	int ready = w->ready;
	struct uvk_dev *wd = w->wd;
	const char *wy = w->why;
	pthread_mutex_unlock(&w->lk);
	if (!ready) {
		*why = "the private device is still being made";
		return 1;
	}
	if (!wd) {
		pthread_join(w->thr, NULL);
		d->jw = NULL;
		free(w);
		*why = wy ? wy : "no private device";
		return -DE_NOTSUP;
	}
	return 0;
}

static void jw_stop(struct uvk_dev *d)
{
	struct jw *w = d->jw;
	if (!w)
		return;
	pthread_mutex_lock(&w->lk);
	w->stop = 1;
	pthread_cond_broadcast(&w->cv);
	pthread_mutex_unlock(&w->lk);
	if (w->thr_on)
		pthread_join(w->thr, NULL);   /* a warm-up in progress finishes first */
	while (w->todo) {
		struct jwjob *j = w->todo;
		w->todo = j->next;
		jw_free(j);
	}
	if (w->wd)
		uvk_destroy(w->wd);
	d->jw = NULL;
	free(w);
}

void uvki_jw_offer(struct uvk_dev *d, uint32_t pk, const char *ids, const struct umtl_pso_desc *md, const void *vs,
                   uint32_t vs_len, const void *fs, uint32_t fs_len, const char *meta, uint32_t meta_len)
{
	struct jw *w = d->jw;
	if (!w || !vs || !vs_len || !fs || fs_len < w->min_bytes || !meta || !meta_len)
		return;
	pthread_mutex_lock(&w->lk);
	int dup = !w->ready || !w->wd || w->stop;
	if (w->retired && !w->retired_logged) {
		jw_ev(w, "first-draw warm-up p:%08x%s: not queued, the private device was destroyed when idle", pk,
		      ids ? ids : "");
		w->retired_logged = 1;
	}
	for (uint32_t k = 0; k < w->n && !dup; k++)
		dup = w->e[k].pk == pk;
	if (!dup && w->n == JW_MAX) {
		if (!w->full_logged)
			jw_ev(w, "first-draw warm-up p:%08x%s: not queued, %u warm-ups this boot already", pk, ids ? ids : "",
			      JW_MAX);
		w->full_logged = 1;
		dup = 1;
	}
	pthread_mutex_unlock(&w->lk);
	if (dup)
		return;
	struct jwjob *j = calloc(1, sizeof(*j));
	if (!j)
		return;
	j->vs = malloc(vs_len);
	j->fs = malloc(fs_len);
	j->meta = malloc(meta_len);
	if (!j->vs || !j->fs || !j->meta) {
		jw_free(j);
		return;
	}
	memcpy(j->vs, vs, vs_len);
	memcpy(j->fs, fs, fs_len);
	memcpy(j->meta, meta, meta_len);
	j->vs_len = vs_len;
	j->fs_len = fs_len;
	j->meta_len = meta_len;
	j->md = *md;
	j->md.vfn = j->md.ffn = NULL;
	j->md.links = NULL;
	j->pk = pk;
	snprintf(j->ids, sizeof(j->ids), "%s", ids ? ids : "");
	j->t_q = uvki_now_ns();
	pthread_mutex_lock(&w->lk);
	dup = w->stop || !w->wd || w->n == JW_MAX;
	for (uint32_t k = 0; k < w->n && !dup; k++)
		dup = w->e[k].pk == pk;   /* another worker offered it meanwhile */
	if (!dup) {
		j->k = w->n;
		w->e[w->n].pk = pk;
		w->e[w->n].state = JW_QUEUED;
		w->e[w->n].drawn = 0;
		w->n++;
		*w->tail = j;
		w->tail = &j->next;
		pthread_cond_broadcast(&w->cv);
	}
	pthread_mutex_unlock(&w->lk);
	if (dup)
		jw_free(j);
}

void uvki_jw_first(struct uvk_dev *d, uint32_t pk, struct cbprof *c)
{
	struct jw *w = d->jw;
	pthread_mutex_lock(&w->lk);
	for (uint32_t k = 0; k < w->n; k++)
		if (w->e[k].pk == pk && !w->e[k].drawn) {
			w->e[k].drawn = 1;
			if (!c->jw_pk) {
				c->jw_pk = pk;
				c->jw_state = w->e[k].state;
			}
			break;
		}
	pthread_mutex_unlock(&w->lk);
}

void uvki_jw_real(struct uvk_dev *d, const struct cbprof *c, uint64_t exec_ns)
{
	struct jw *w = d->jw;
	int st = c->jw_state >= 0 && c->jw_state <= JW_SKIPPED ? c->jw_state : 0;
	pthread_mutex_lock(&w->lk);
	jw_ev(w, "first-draw warm-up p:%08x: the guest's first draw of it ran in a command buffer of %.0f ms (%u draws, "
	      "%u first uses in it); its warm-up was %s when it was recorded", c->jw_pk, (double)exec_ns / 1e6, c->draws,
	      c->firsts, jw_sname[st]);
	pthread_mutex_unlock(&w->lk);
}

int uvk_jw_event(struct uvk_dev *d, char *out, size_t cap)
{
	struct jw *w = d->jw;
	if (!w)
		return 0;
	pthread_mutex_lock(&w->lk);
	if (!w->nev) {
		pthread_mutex_unlock(&w->lk);
		return 0;
	}
	snprintf(out, cap, "%s%s", w->ev[0], w->ev_lost ? " (earlier warm-up lines not logged)" : "");
	memmove(&w->ev[0], &w->ev[1], (w->nev - 1) * sizeof(w->ev[0]));
	w->nev--;
	w->ev_lost = 0;
	pthread_mutex_unlock(&w->lk);
	return 1;
}

void uvk_jw_stats(struct uvk_dev *d, uint32_t *offered, uint32_t *done, uint32_t *failed, uint32_t *skipped)
{
	struct jw *w = d->jw;
	*offered = *done = *failed = *skipped = 0;
	if (!w)
		return;
	pthread_mutex_lock(&w->lk);
	*offered = w->n;
	*done = w->done;
	*failed = w->failed;
	*skipped = w->skipped;
	pthread_mutex_unlock(&w->lk);
}

static long jw_status_kib(const char *key)   /* self-test only */
{
	FILE *f = fopen("/proc/self/status", "r");
	char l[256];
	long v = -1;
	size_t kl = strlen(key);
	while (f && fgets(l, sizeof(l), f))
		if (!strncmp(l, key, kl))
			v = strtol(l + kl, NULL, 10);
	if (f)
		fclose(f);
	return v;
}

int uvk_jw_selftest(struct uvk_dev *d, const uint8_t *blob, size_t len, int cold)
{
	struct jwjob j;
	memset(&j, 0, sizeof(j));
	const uint8_t *vs, *fs;
	const char *meta;
	int i = uvki_rec_largest(blob, len, &j.md, &vs, &j.vs_len, &fs, &j.fs_len, &meta, &j.meta_len);
	if (i < 0) {
		printf("jitwarm-test: no usable recipe in the blob\n");
		return 1;
	}
	j.vs = (uint8_t *)(uintptr_t)vs;
	j.fs = (uint8_t *)(uintptr_t)fs;
	j.meta = (char *)(uintptr_t)meta;
	j.pk = 0x7e570000u | (uint32_t)i;
	printf("jitwarm-test: recipe %d: vertex %u, fragment %u, meta %u bytes; %u color (format %u), depth %u, stencil "
	       "%u; VmHWM %ld MiB, VmRSS %ld MiB, RssAnon %ld MiB, VmData %ld MiB\n", i, j.vs_len, j.fs_len, j.meta_len,
	       j.md.ncolor, j.md.color[0].pixel_format, j.md.depth_format, j.md.stencil_format,
	       jw_status_kib("VmHWM:") >> 10, jw_status_kib("VmRSS:") >> 10, jw_status_kib("RssAnon:") >> 10,
	       jw_status_kib("VmData:") >> 10);
	char why[224] = "", l[512];
	if (!cold) {
		struct jw *w = d->jw;
		if (!w)
			return 1;
		uint64_t t0 = uvki_now_ns();
		uvki_jw_offer(d, j.pk, " (test)", &j.md, vs, j.vs_len, fs, j.fs_len, meta, j.meta_len);
		pthread_mutex_lock(&w->lk);
		while (w->todo || w->busy)
			pthread_cond_wait(&w->cv, &w->lk);
		pthread_mutex_unlock(&w->lk);
		while (uvk_jw_event(d, l, sizeof(l)))
			printf("jitwarm-test: %s\n", l);
		printf("jitwarm-test: warm-up %.0f ms; VmHWM %ld MiB, VmRSS %ld MiB, RssAnon %ld MiB\n",
		       (double)(uvki_now_ns() - t0) / 1e6, jw_status_kib("VmHWM:") >> 10, jw_status_kib("VmRSS:") >> 10,
		       jw_status_kib("RssAnon:") >> 10);
		malloc_trim(0);   /* as metald's main loop does after a warm-up line */
		printf("jitwarm-test: after malloc_trim: VmRSS %ld MiB, RssAnon %ld MiB\n", jw_status_kib("VmRSS:") >> 10,
		       jw_status_kib("RssAnon:") >> 10);
	}
	/* the main device: other dummy values (a 2 MiB buffer: other addresses and bounds in the push block) */
	uint64_t bns = 0, dns = 0;
	int rc = jw_run(d, &j, 2u << 20, &bns, &dns, why, sizeof(why));
	printf("jitwarm-test: main device: %s; VkPipeline %.0f ms, first draw %.0f ms (%s); VmHWM %ld MiB, RssAnon "
	       "%ld MiB, VmData %ld MiB\n", rc ? why : "drawn", (double)bns / 1e6, (double)dns / 1e6,
	       cold ? "cold" : "after the warm-up", jw_status_kib("VmHWM:") >> 10, jw_status_kib("RssAnon:") >> 10,
	       jw_status_kib("VmData:") >> 10);
	while (uvk_jw_event(d, l, sizeof(l)))
		printf("jitwarm-test: %s\n", l);
	malloc_trim(0);
	printf("jitwarm-test: after malloc_trim: VmRSS %ld MiB, RssAnon %ld MiB\n", jw_status_kib("VmRSS:") >> 10,
	       jw_status_kib("RssAnon:") >> 10);
	if (d->jw) {   /* what the idle private device holds: the worker destroys it after JW_IDLE_MS without work */
		struct jw *w = d->jw;
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += JW_IDLE_MS / 1000 + 10;
		pthread_mutex_lock(&w->lk);
		int r = 0;
		while (!w->retired && !r)
			r = pthread_cond_timedwait(&w->cv, &w->lk, &ts);
		int gone = w->retired;
		pthread_mutex_unlock(&w->lk);
		char ev[448];
		while (uvk_jw_event(d, ev, sizeof(ev)))
			printf("jitwarm-test: %s\n", ev);
		malloc_trim(0);
		printf("jitwarm-test: private device %s; after malloc_trim: VmRSS %ld MiB, RssAnon %ld MiB\n",
		       gone ? "destroyed by the worker when idle" : "still there (timed out)", jw_status_kib("VmRSS:") >> 10,
		       jw_status_kib("RssAnon:") >> 10);
		jw_stop(d);
	}
	return rc ? 1 : 0;
}
