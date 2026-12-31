/*
 * UMGPU host backend core: shared-memory layout, rings, slots, kernel ring, worker and
 * completion threads, guest memory import/shadowing, deferred destruction.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umgpu_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define ALIGN_UP(x, a) (((x) + (uint64_t)(a) - 1) & ~((uint64_t)(a) - 1))
#define RING_HDR_BYTES 256u
#define TOMB ((struct obj *)1)

/* ------------------------------------------------------------------ geometry */
struct geom {
	uint32_t nslots, cmd, resp, kr;
	uint32_t kring_off, slot_off, slot_size, cmd_off, resp_off;
	uint64_t total;
};

static int pow2(uint32_t v) { return v >= 4096 && (v & (v - 1)) == 0; }

static int compute_geom(const struct umgpu_config *c, struct geom *g)
{
	g->nslots = c->nslots ? c->nslots : 16;
	g->cmd = c->cmd_ring_size ? c->cmd_ring_size : 512u * 1024;
	g->resp = c->resp_ring_size ? c->resp_ring_size : 64u * 1024;
	g->kr = c->kring_size ? c->kring_size : 64u * 1024;
	if (g->nslots > UMGPU_MAX_SLOTS || !pow2(g->cmd) || !pow2(g->resp) || !pow2(g->kr))
		return -1;
	g->kring_off = UMGPU_SLOT_ALIGN;
	g->slot_off = (uint32_t)ALIGN_UP(g->kring_off + RING_HDR_BYTES + g->kr, UMGPU_SLOT_ALIGN);
	g->cmd_off = (uint32_t)ALIGN_UP(sizeof(struct umgpu_slot_status), UMGPU_SLOT_ALIGN);
	g->resp_off = (uint32_t)ALIGN_UP(g->cmd_off + RING_HDR_BYTES + g->cmd, UMGPU_SLOT_ALIGN);
	g->slot_size = (uint32_t)ALIGN_UP(g->resp_off + RING_HDR_BYTES + g->resp, UMGPU_SLOT_ALIGN);
	g->total = g->slot_off + (uint64_t)g->slot_size * g->nslots;
	return 0;
}

uint64_t umgpu_shm_size(const struct umgpu_config *cfg)
{
	struct geom g;
	return compute_geom(cfg, &g) ? 0 : g.total;
}

static void ring_init(struct ring_view *r, void *base, uint32_t size)
{
	r->hdr = base;
	memset(r->hdr, 0, RING_HDR_BYTES);
	r->hdr->size = size;
	r->hdr->data_offset = RING_HDR_BYTES;
	r->data = (uint8_t *)base + RING_HDR_BYTES;
	r->size = size;
}

/* ------------------------------------------------------------------ object table */
static uint32_t hash32(uint32_t x)
{
	x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
	return x;
}

struct obj *objtab_get(struct objtab *t, uint32_t id)
{
	if (!t->cap || id == 0)
		return NULL;
	for (uint32_t i = hash32(id) & (t->cap - 1), k = 0; k < t->cap; i = (i + 1) & (t->cap - 1), k++) {
		struct obj *o = t->v[i];
		if (!o)
			return NULL;
		if (o != TOMB && o->id == id)
			return o;
	}
	return NULL;
}

static int objtab_grow(struct objtab *t)
{
	uint32_t ncap = t->cap ? t->cap * 2 : 256;
	struct obj **nv = calloc(ncap, sizeof(*nv));
	if (!nv)
		return -1;
	for (uint32_t i = 0; i < t->cap; i++) {
		struct obj *o = t->v[i];
		if (!o || o == TOMB)
			continue;
		uint32_t j = hash32(o->id) & (ncap - 1);
		while (nv[j])
			j = (j + 1) & (ncap - 1);
		nv[j] = o;
	}
	free(t->v);
	t->v = nv;
	t->cap = ncap;
	t->used = t->n;
	return 0;
}

int objtab_put(struct objtab *t, struct obj *o)
{
	if (objtab_get(t, o->id))
		return -DE_EXIST;
	if ((t->used + 1) * 4 >= t->cap * 3 && objtab_grow(t))
		return -DE_NOMEM;
	uint32_t i = hash32(o->id) & (t->cap - 1);
	while (t->v[i] && t->v[i] != TOMB)
		i = (i + 1) & (t->cap - 1);
	if (!t->v[i])
		t->used++;
	t->v[i] = o;
	t->n++;
	return 0;
}

struct obj *objtab_del(struct objtab *t, uint32_t id)
{
	if (!t->cap)
		return NULL;
	for (uint32_t i = hash32(id) & (t->cap - 1), k = 0; k < t->cap; i = (i + 1) & (t->cap - 1), k++) {
		struct obj *o = t->v[i];
		if (!o)
			return NULL;
		if (o != TOMB && o->id == id) {
			t->v[i] = TOMB;
			t->n--;
			return o;
		}
	}
	return NULL;
}

/* ------------------------------------------------------------------ responses / errors */
int resp_post(struct slot *s, const void *rec, uint32_t size)
{
	struct ring_view *r = &s->resp;
	if (size & 7u || size > r->size / 2)
		return -1;
	uint32_t head = r->hdr->head;
	uint32_t tail = __atomic_load_n(&r->hdr->tail, __ATOMIC_ACQUIRE);
	uint32_t off = head & (r->size - 1);
	uint32_t pad = (r->size - off < size) ? r->size - off : 0;
	if ((uint32_t)(head - tail) + pad + size > r->size) {
		s->resp_dropped++;
		return -1;
	}
	if (pad) {
		struct umgpu_rec_hdr ph = { UMGPU_RESP_PAD, 0, pad };
		memcpy(r->data + off, &ph, sizeof(ph));
		head += pad;
		off = 0;
	}
	memcpy(r->data + off, rec, size);
	__atomic_store_n(&r->hdr->head, head + size, __ATOMIC_RELEASE);
	return 0;
}

void slot_error(struct umgpu_dev *d, struct slot *s, int err, int vkres, uint32_t op, uint32_t obj)
{
	if (d->cfg.verbose)
		fprintf(stderr, "umgpu: slot %u op 0x%x obj %u: err %d vk %d at %llu\n", s->idx, op, obj, err, vkres,
		        (unsigned long long)s->pos);
	if (s->st->error == 0) {
		s->st->error_op = op;
		s->st->error_obj = obj;
		__atomic_store_n(&s->st->error, -err, __ATOMIC_RELEASE);
	}
	struct umgpu_resp_error e = { { UMGPU_RESP_ERROR, 0, sizeof(e) }, -err, vkres, op, obj, s->pos };
	resp_post(s, &e, sizeof(e));
	__atomic_fetch_or(&d->hdr->irq_slots, 1ull << s->idx, __ATOMIC_ACQ_REL);
	if (d->env.raise_irq)
		d->env.raise_irq(d->env.ctx);
}

/* ------------------------------------------------------------------ guest memory */
static void *g_hva(struct umgpu_dev *d, uint64_t pa, uint64_t len)
{
	return d->env.pa_to_hva ? d->env.pa_to_hva(d->env.ctx, pa, len) : NULL;
}

static int guest_xfer(struct umgpu_dev *d, struct mem *m, uint64_t off, void *buf, uint64_t len, int out)
{
	if (m->kind == MEM_DEVICE || off > m->size || len > m->size - off)
		return -DE_INVAL;
	if (m->hva) {
		if (out) memcpy(m->hva + off, buf, len); else memcpy(buf, m->hva + off, len);
		return 0;
	}
	uint64_t pos = 0;
	uint8_t *b = buf;
	for (uint32_t i = 0; i < m->nsegs && len; i++) {
		uint64_t sl = m->segs[i].len;
		if (off >= pos + sl) {
			pos += sl;
			continue;
		}
		uint64_t so = off - pos, n = sl - so < len ? sl - so : len;
		uint8_t *h = g_hva(d, m->segs[i].pa + so, n);
		if (!h)
			return -DE_INVAL;
		if (out) memcpy(h, b, n); else memcpy(b, h, n);
		b += n; off += n; len -= n; pos += sl;
	}
	return len ? -DE_INVAL : 0;
}

int guest_copy_in(struct umgpu_dev *d, struct mem *m, uint64_t off, void *dst, uint64_t len)
{
	return guest_xfer(d, m, off, dst, len, 0);
}

int guest_copy_out(struct umgpu_dev *d, struct mem *m, uint64_t off, const void *src, uint64_t len)
{
	return guest_xfer(d, m, off, (void *)src, len, 1);
}

/* the memfd and offset behind [pa, pa+len): guest RAM or the P-G8 GPU window; -1 if neither holds all of it */
static int seg_fd(const struct umgpu_dev *d, uint64_t pa, uint64_t len, off_t *off)
{
	const struct umdev_env *e = &d->env;
	if (e->ram_fd >= 0 && pa >= e->ram_phys_base && len <= e->ram_size && pa - e->ram_phys_base <= e->ram_size - len) {
		*off = (off_t)(pa - e->ram_phys_base);
		return e->ram_fd;
	}
	if (e->gpu_size && e->gpu_fd >= 0 && pa >= e->gpu_phys_base && len <= e->gpu_size &&
	    pa - e->gpu_phys_base <= e->gpu_size - len) {
		*off = (off_t)(pa - e->gpu_phys_base);
		return e->gpu_fd;
	}
	return -1;
}

/* contiguous host view of the segment list, or NULL */
static uint8_t *contiguous_view(struct umgpu_dev *d, struct mem *m)
{
	int contig = 1;
	for (uint32_t i = 1; i < m->nsegs; i++)
		if (m->segs[i].pa != m->segs[i - 1].pa + m->segs[i - 1].len)
			contig = 0;
	if (contig)
		return g_hva(d, m->segs[0].pa, m->size);
	off_t off;
	for (uint32_t i = 0; i < m->nsegs; i++)
		if (seg_fd(d, m->segs[i].pa, m->segs[i].len, &off) < 0)
			return NULL;
	void *va = mmap(NULL, m->size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (va == MAP_FAILED)
		return NULL;
	uint64_t pos = 0;
	for (uint32_t i = 0; i < m->nsegs; i++) {
		int fd = seg_fd(d, m->segs[i].pa, m->segs[i].len, &off);
		void *r = mmap((uint8_t *)va + pos, m->segs[i].len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, off);
		if (r == MAP_FAILED) {
			munmap(va, m->size);
			return NULL;
		}
		pos += m->segs[i].len;
	}
	m->remap = va;
	m->remap_len = m->size;
	return va;
}

/* the kernel record's own consistency: id range, segment table inside the record, every segment page aligned and
   inside guest RAM or the GPU window, sizes add up (shared by both slot classes) */
int memory_check(struct umgpu_dev *d, const struct umgpu_k_memory_import *r, uint32_t rsize)
{
	if (r->id < UMGPU_KERNEL_ID_BASE || r->id > UMGPU_MAX_ID || r->nsegs == 0 || r->nsegs > 65536 ||
	    sizeof(*r) + (uint64_t)r->nsegs * sizeof(struct umgpu_seg) > rsize || r->size == 0)
		return -DE_INVAL;
	uint64_t total = 0;
	for (uint32_t i = 0; i < r->nsegs; i++) {
		const struct umgpu_seg *sg = &r->segs[i];
		if ((sg->pa & 4095) || (sg->len & 4095) || sg->len == 0 || !g_hva(d, sg->pa, sg->len))
			return -DE_INVAL;
		total += sg->len;
	}
	return total == r->size ? 0 : -DE_INVAL;
}

int memory_import(struct umgpu_dev *d, struct slot *s, const struct umgpu_k_memory_import *r, uint32_t rsize)
{
	struct umgpu_vk *vk = &d->vk;
	int chk = memory_check(d, r, rsize);
	if (chk)
		return chk;
	struct obj *o = calloc(1, sizeof(*o));
	struct mem *m = calloc(1, sizeof(*m));
	if (m)
		m->refs = 1;
	if (!o || !m) {
		free(o); free(m);
		return -DE_NOMEM;
	}
	m->size = r->size;
	m->flags = r->flags;
	m->nsegs = r->nsegs;
	m->segs = malloc(r->nsegs * sizeof(struct umgpu_seg));
	if (!m->segs) {
		free(o); free(m);
		return -DE_NOMEM;
	}
	memcpy(m->segs, r->segs, r->nsegs * sizeof(struct umgpu_seg));
	o->id = r->id;
	o->type = OT_MEM;
	o->slot = (uint16_t)s->idx;
	o->u.mem = m;

	VkResult res = VK_ERROR_FEATURE_NOT_PRESENT;
	uint8_t *view = contiguous_view(d, m);
	if (d->has_host_import && view && ((uintptr_t)view % d->host_ptr_align) == 0 && m->size % d->host_ptr_align == 0) {
		VkMemoryHostPointerPropertiesEXT hp = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
		res = vk->vkGetMemoryHostPointerPropertiesEXT(d->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
		                                              view, &hp);
		int ti = res == VK_SUCCESS ? umgpu_find_memtype(d, hp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0) : -1;
		if (ti < 0 && res == VK_SUCCESS)
			ti = umgpu_find_memtype(d, hp.memoryTypeBits, 0, 0);
		if (ti >= 0) {
			VkImportMemoryHostPointerInfoEXT imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
				.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = view };
			VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp,
			                            .allocationSize = m->size, .memoryTypeIndex = (uint32_t)ti };
			res = vk->vkAllocateMemory(d->dev, &ai, NULL, &m->vk);
			if (res == VK_SUCCESS) {
				m->kind = MEM_GUEST_IMPORT;
				m->type_index = (uint32_t)ti;
				m->hva = view;
			}
		} else {
			res = VK_ERROR_FEATURE_NOT_PRESENT;
		}
	}
	if (res != VK_SUCCESS) {
		/* shadow: host-visible device memory mirrored around submits */
		m->hva = view;  /* may be NULL: copies then walk the segments */
		int ti = umgpu_find_memtype(d, UINT32_MAX, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
		if (ti < 0)
			ti = umgpu_find_memtype(d, UINT32_MAX, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0);
		VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = m->size,
		                            .memoryTypeIndex = (uint32_t)ti };
		if (ti < 0 || vk->vkAllocateMemory(d->dev, &ai, NULL, &m->vk) != VK_SUCCESS ||
		    vk->vkMapMemory(d->dev, m->vk, 0, VK_WHOLE_SIZE, 0, (void **)&m->shadow) != VK_SUCCESS) {
			destroy_obj(d, o);
			return -DE_NOMEM;
		}
		m->kind = MEM_GUEST_SHADOW;
		m->type_index = (uint32_t)ti;
		m->shadow_coherent = !!(d->memprops.memoryTypes[ti].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
		guest_copy_in(d, m, 0, m->shadow, m->size);
	}
	int rc = objtab_put(&s->tab, o);
	if (rc) {
		destroy_obj(d, o);
		return rc;
	}
	if (d->cfg.verbose)
		fprintf(stderr, "umgpu: slot %u mem %#x %llu bytes %s\n", s->idx, r->id, (unsigned long long)m->size,
		        m->kind == MEM_GUEST_IMPORT ? "imported zero-copy" : "shadowed");
	return 0;
}

/* ------------------------------------------------------------------ objects */
void mem_unref(struct umgpu_dev *d, struct mem *m)
{
	if (--m->refs > 0)
		return;
	struct umgpu_vk *vk = &d->vk;
	if (m->shadow)
		vk->vkUnmapMemory(d->dev, m->vk);
	if (m->vk)
		vk->vkFreeMemory(d->dev, m->vk, NULL);
	if (m->remap)
		munmap(m->remap, m->remap_len);   /* after vkFreeMemory: an imported host pointer may point into it */
	free(m->segs);
	free(m);
}

void img_unref(struct img *im)
{
	if (--im->refs > 0)
		return;
	struct umgpu_vk *vk = &im->dev->vk;
	vk->vkDestroyImage(im->dev->dev, im->vk, NULL);
	if (im->own)
		vk->vkFreeMemory(im->dev->dev, im->own, NULL);
	if (im->mem)
		mem_unref(im->dev, im->mem);
	free(im);
}

/* K_MEMORY_RELEASE: drop every table object of the slot that is bound to m (buffers, images, views of those
   images) so no later recording can reach the guest pages; recordings already made are invalidated via
   destroy_gen. Called with the GPU idle up to progress_submitted. Guest-bound images are never exported. */
static void revoke_dependents(struct umgpu_dev *d, struct slot *s, struct mem *m)
{
	int n = 0;
	for (uint32_t i = 0; i < s->tab.cap; i++) {
		struct obj *o = s->tab.v[i];
		if (!o || o == TOMB)
			continue;
		int dep = (o->type == OT_BUF && o->u.buf.mem == m) || (o->type == OT_IMG && o->u.img->mem == m) ||
		          (o->type == OT_VIEW && o->u.view.img->mem == m);
		if (!dep)
			continue;
		if (objtab_del(&s->tab, o->id) != o)
			continue;
		destroy_obj(d, o);
		n++;
	}
	s->destroy_gen++;
	if (n && d->cfg.verbose)
		fprintf(stderr, "umgpu: slot %u: released memory took %d dependent objects with it\n", s->idx, n);
}

void destroy_obj(struct umgpu_dev *d, struct obj *o)
{
	struct umgpu_vk *vk = &d->vk;
	VkDevice dev = d->dev;
	switch (o->type) {
	case OT_MEM: mem_unref(d, o->u.mem); break;
	case OT_BUF:
		vk->vkDestroyBuffer(dev, o->u.buf.vk, NULL);
		if (o->u.buf.mem)
			mem_unref(d, o->u.buf.mem);
		break;
	case OT_IMG: img_unref(o->u.img); break;
	case OT_VIEW: vk->vkDestroyImageView(dev, o->u.view.vk, NULL); img_unref(o->u.view.img); break;
	case OT_SAMPLER: vk->vkDestroySampler(dev, o->u.sampler, NULL); break;
	case OT_SHADER: vk->vkDestroyShaderModule(dev, o->u.shader, NULL); break;
	case OT_SETL: vk->vkDestroyDescriptorSetLayout(dev, o->u.setl, NULL); break;
	case OT_PLAYOUT: vk->vkDestroyPipelineLayout(dev, o->u.playout, NULL); break;
	case OT_PIPE: vk->vkDestroyPipeline(dev, o->u.pipe.vk, NULL); break;
	case OT_SEM: vk->vkDestroySemaphore(dev, o->u.sem.vk, NULL); break;
	case OT_CB: break; /* freed with the slot's pool */
	default: break;
	}
	free(o);
}

void defer(struct umgpu_dev *d, struct deferred *df)
{
	df->next = NULL;
	*d->deferred_tail = df;
	d->deferred_tail = &df->next;
	pthread_cond_broadcast(&d->done_cv);
}

/* ------------------------------------------------------------------ submission */
static void shadow_sync(struct umgpu_dev *d, struct slot *s, int out)
{
	struct objtab *t = &s->tab;
	for (uint32_t i = 0; i < t->cap; i++) {
		struct obj *o = t->v[i];
		if (!o || o == TOMB || o->type != OT_MEM)
			continue;
		struct mem *m = o->u.mem;
		if (m->kind != MEM_GUEST_SHADOW || !(m->flags & UMGPU_MEMF_COHERENT))
			continue;
		if (out) {
			if (!(m->flags & UMGPU_MEMF_READONLY))
				guest_copy_out(d, m, 0, m->shadow, m->size);
		} else {
			guest_copy_in(d, m, 0, m->shadow, m->size);
		}
	}
}

/* Submit one batch. Every batch waits for the previous one (progress n-1) and signals progress n:
   Metal command buffers on a queue execute in order, and this keeps timeline signals monotonic. */
int submit_batch(struct umgpu_dev *d, struct slot *s, const VkCommandBuffer *cbs, uint32_t ncb,
                 const VkSemaphoreSubmitInfo *waits, uint32_t nwait,
                 const VkSemaphoreSubmitInfo *signals, uint32_t nsignal, uint64_t *value_out)
{
	VkSemaphoreSubmitInfo w[65], sg[65];
	VkCommandBufferSubmitInfo c[64];
	if (ncb > 64 || nwait > 64 || nsignal > 64)
		return -DE_2BIG;
	for (uint32_t i = 0; i < ncb; i++)
		c[i] = (VkCommandBufferSubmitInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cbs[i] };
	if (nwait)
		memcpy(w, waits, nwait * sizeof(*w));
	if (nsignal)
		memcpy(sg, signals, nsignal * sizeof(*sg));
	uint64_t n = d->progress_submitted + 1;
	w[nwait++] = (VkSemaphoreSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = d->progress,
	                                      .value = n - 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
	sg[nsignal++] = (VkSemaphoreSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = d->progress,
	                                         .value = n, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
	if (s)
		shadow_sync(d, s, 0);
	VkSubmitInfo2 si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = nwait,
	                     .pWaitSemaphoreInfos = w, .commandBufferInfoCount = ncb, .pCommandBufferInfos = c,
	                     .signalSemaphoreInfoCount = nsignal, .pSignalSemaphoreInfos = sg };
	VkResult r = d->vk.vkQueueSubmit2(d->queue, 1, &si, VK_NULL_HANDLE);
	if (r != VK_SUCCESS) {
		if (r == VK_ERROR_DEVICE_LOST)
			mark_lost(d);
		return r;
	}
	d->progress_submitted = n;
	if (s) {
		struct deferred *df = calloc(1, sizeof(*df));
		if (df) {
			df->at = n;
			df->kind = DF_SHADOW_OUT;
			df->slot = s->idx;
			defer(d, df);
		}
	}
	pthread_cond_broadcast(&d->done_cv);
	if (value_out)
		*value_out = n;
	return 0;
}

/* d->lock held. Sticky; hdr->device_lost only reports it to the guest (umgpu_internal.h: lost). */
void mark_lost(struct umgpu_dev *d)
{
	const int first = !d->lost;
	d->lost = 1;
	__atomic_store_n(&d->hdr->device_lost, 1, __ATOMIC_RELEASE);
	if (first)
		held_kick(d);   /* slots with held work or a stopped ring: drop it, drain, report DEVICE_LOST once */
}

/* Wait (d->lock not held) until progress reaches want. Out-of-memory results are retried, 4 times with 10..80 ms
   pauses; any result other than success or timeout is final. */
#define WAIT_OOM_RETRIES 4
VkResult wait_progress(struct umgpu_dev *d, uint64_t want, uint64_t timeout_ns)
{
	VkSemaphoreWaitInfo wi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
	                           .pSemaphores = &d->progress, .pValues = &want };
	for (int i = 0;; i++) {
		VkResult r = d->vk.vkWaitSemaphores(d->dev, &wi, timeout_ns);
		if ((r != VK_ERROR_OUT_OF_HOST_MEMORY && r != VK_ERROR_OUT_OF_DEVICE_MEMORY) || i == WAIT_OOM_RETRIES)
			return r;
		usleep(10000u << i);
	}
}

/* d->lock held, after a close's or release's wait. 0 only if the wait succeeded and the device was never lost: else
   the work may still touch guest pages, so the record is answered -DE_IO and the kernel keeps or leaks them. Each
   such answer is counted; logged at 1, 2, 4, 8, ... A failed wait marks the device lost (sticky: a lost device may
   later report VK_SUCCESS, and every later close or release still fails). */
static int wait_checked(struct umgpu_dev *d, const struct slot *s, const char *what, VkResult r)
{
	if (r == VK_SUCCESS && !d->lost)
		return 0;
	if (r == VK_TIMEOUT && !d->lost) {
		/* no progress for UMGPU_WAIT_LIMIT_NS (or still stalled): not a loss, the work may still finish. -DE_IO so the
		   kernel keeps the pages; the objects are kept (wait_keeps_objects) */
		uint64_t n = atomic_fetch_add(&d->wait_timeouts, 1) + 1;
		if (!(n & (n - 1)))
			fprintf(stderr, "umgpu: slot %u %s: no GPU progress for %llu s (stalled at %llu), answering -EIO; the "
			        "kernel keeps the pages, the host keeps the objects (%llu such answers so far)\n", s->idx, what,
			        (unsigned long long)(UMGPU_WAIT_LIMIT_NS / 1000000000ull),
			        (unsigned long long)atomic_load(&d->stall_at), (unsigned long long)n);
		return -DE_IO;
	}
	if (r != VK_SUCCESS)
		mark_lost(d);
	uint64_t n = atomic_fetch_add(&d->wait_failures, 1) + 1;
	if (!(n & (n - 1)))
		fprintf(stderr, "umgpu: slot %u %s: GPU wait failed or device lost (vk %d), answering -EIO so the kernel "
		        "keeps the pages (%llu such answers so far, %llu host objects kept)\n", s->idx, what, (int)r,
		        (unsigned long long)n, (unsigned long long)d->leaked_objs);
	return -DE_IO;
}

/* the wait gave up on out of memory or a timeout: the device may still run the work, so its objects must not be
   destroyed */
static int wait_keeps_objects(VkResult r)
{
	return r != VK_SUCCESS && r != VK_ERROR_DEVICE_LOST;
}

static uint64_t progress_now(struct umgpu_dev *d)
{
	uint64_t c = 0;
	if (d->vk.vkGetSemaphoreCounterValue(d->dev, d->progress, &c) != VK_SUCCESS)
		return 0;
	return c;
}

/* d->lock not held. The stall is set under d->lock after a fresh counter read: the completer clears it under the same
   lock when it takes a value other than stall_at, so a batch that completes meanwhile cannot leave it set with the
   completer asleep (it either moved the counter before this read, or the completer has not taken it yet). */
VkResult wait_progress_limited(struct umgpu_dev *d, uint64_t want)
{
	uint64_t c0 = progress_now(d);
	if (c0 < want && atomic_load(&d->stalled) && c0 == atomic_load(&d->stall_at))
		return VK_TIMEOUT;   /* still stalled: fail at once, not another 20 s on the only worker */
	/* otherwise always the real wait, as before: it also reports a lost device or out of memory */
	for (;;) {
		VkResult r = wait_progress(d, want, UMGPU_WAIT_LIMIT_NS);
		if (r != VK_TIMEOUT)
			return r;
		pthread_mutex_lock(&d->lock);
		uint64_t c = progress_now(d);
		const int stall = c < want && c == c0;
		if (stall) {
			atomic_store(&d->stall_at, c);
			atomic_store(&d->stalled, 1);
		}
		pthread_mutex_unlock(&d->lock);
		if (c >= want)
			return VK_SUCCESS;
		if (stall)
			return VK_TIMEOUT;
		c0 = c;   /* slow but moving: wait on */
	}
}

/* ------------------------------------------------------------------ held work (umgpu_internal.h: struct slot) */
static void held_kick_slot(struct umgpu_dev *d, struct slot *s)
{
	atomic_fetch_or(&d->pending, 1ull << UMGPU_QUEUE_SLOT(s->idx));
	pthread_cond_signal(&d->work_cv);
}

int held_covered(struct umgpu_dev *d, const struct held_sem *w, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		if (w[i].o->u.sem.sig_max >= w[i].v)
			continue;   /* a queued batch signals it: no Vulkan call on the common path */
		uint64_t c = 0;
		d->vk.vkGetSemaphoreCounterValue(d->dev, w[i].o->u.sem.vk, &c);
		if (c < w[i].v)
			return 0;
	}
	return 1;
}

/* may s take one more entry of this kind? Batches: UMGPU_HELD_MAX and UMGPU_HELD_BYTES; destroy entries (no bytes
   counted): UMGPU_DEFER_MAX, so a client that frees many objects behind one waiting batch is not failed early */
int held_full(const struct slot *s, int kind)
{
	if (kind == HE_DEFER)
		return s->ndefer >= UMGPU_DEFER_MAX;
	return s->nheld >= UMGPU_HELD_MAX || s->held_bytes >= UMGPU_HELD_BYTES;
}

void slot_fail(struct umgpu_dev *d, struct slot *s, int err, int vkres)
{
	if (!s->failed) {
		s->failed = 1;
		__atomic_fetch_add(&d->slots_failed, 1, __ATOMIC_RELAXED);
		slot_error(d, s, err, vkres, 0, 0);
		fprintf(stderr, "umgpu: slot %u failed (error %d, vk %d): its later commands are dropped until it is reopened "
		        "(%llu slots failed so far)\n", s->idx, -err, vkres, (unsigned long long)d->slots_failed);
	}
	(void)held_drop(d, s);
	s->ring_stalled = 0;
}

int held_push(struct umgpu_dev *d, struct slot *s, struct held *e)
{
	if (held_full(s, e->kind)) {
		slot_fail(d, s, DE_NOMEM, 0);   /* inside an EXEC_STREAM (the ring itself stops before the cap) */
		return -DE_NOMEM;
	}
	if (!s->held)
		s->held_tail = &s->held;
	e->next = NULL;
	*s->held_tail = e;
	s->held_tail = &e->next;
	if (e->kind == HE_DEFER)
		s->ndefer++;
	else {
		s->nheld++;
		__atomic_fetch_add(&d->held_total, 1, __ATOMIC_RELAXED);
	}
	s->held_bytes += e->bytes;
	return 0;
}

void held_defer(struct umgpu_dev *d, struct slot *s, struct deferred *df)
{
	struct held *e = calloc(1, sizeof(*e));
	if (e) {
		e->kind = HE_DEFER;
		e->df = df;
		e->bytes = 0;   /* bounded by UMGPU_DEFER_MAX alone (held_full) */
		if (!held_push(d, s, e))
			return;
		free(e);
	}
	/* out of memory for the entry: order it behind the held work by failing the slot, which drops that work (the
	   FIFO-full path did the same already); then it needs only the queued work */
	if (s->held)
		slot_fail(d, s, DE_NOMEM, 0);
	df->at = d->progress_submitted;
	defer(d, df);
}

static struct held *held_pop(struct slot *s)
{
	struct held *e = s->held;
	s->held = e->next;
	if (!s->held)
		s->held_tail = &s->held;
	if (e->kind == HE_DEFER)
		s->ndefer--;
	else
		s->nheld--;
	s->held_bytes -= e->bytes;
	return e;
}

static void held_defer_now(struct umgpu_dev *d, struct held *e)
{
	e->df->at = d->progress_submitted;   /* behind every batch queued so far, the released held ones included */
	defer(d, e->df);
}

void held_drain(struct umgpu_dev *d, struct slot *s)
{
	if (d->lost || s->failed) {
		(void)held_drop(d, s);
		return;
	}
	int moved = 0;
	while (s->held) {
		struct held *e = s->held;
		if (e->kind != HE_DEFER && !held_covered(d, e->w, e->nwait))
			break;
		/* present staging in flight: stop above the budget (one present always goes), go on as they complete */
		if (e->kind == HE_PRESENT && d->staging_bytes &&
		    d->staging_bytes + present_staging_bytes(e) > UMGPU_STAGING_BUDGET)
			break;
		held_pop(s);
		moved = 1;
		if (e->kind == HE_DEFER)
			held_defer_now(d, e);
		else if (e->kind == HE_SUBMIT)
			release_submit(d, s, e);
		else
			release_present(d, s, e);
		free(e);
	}
	if (moved && s->ring_stalled) {
		s->ring_stalled = 0;   /* process_slot reads on (and stops again if it still has to) */
		held_kick_slot(d, s);
	}
}

uint32_t held_drop(struct umgpu_dev *d, struct slot *s)
{
	uint32_t n = 0;
	while (s->held) {
		struct held *e = held_pop(s);
		if (e->kind == HE_DEFER) {
			held_defer_now(d, e);
		} else {
			n++;
			for (uint32_t i = 0; i < e->ncb; i++)   /* never ran: the slot may re-record them */
				e->cbo[i]->u.cb.busy_until = d->progress_submitted;
		}
		free(e);
	}
	s->ring_stalled = 0;
	__atomic_fetch_add(&d->held_dropped, n, __ATOMIC_RELAXED);
	return n;
}

/* a DF_PRESENT of this slot that will signal one of its semaphores: the completer may still release held work */
static int held_present_pending(const struct umgpu_dev *d, const struct slot *s)
{
	for (const struct deferred *df = d->deferred; df; df = df->next)
		if (df->kind == DF_PRESENT && df->slot == s->idx && df->signal_sem)
			return 1;
	return 0;
}

void held_kick(struct umgpu_dev *d)
{
	for (uint32_t i = 0; d->slots && i < d->nslots; i++)
		if (d->slots[i].held && d->slots[i].open)
			held_kick_slot(d, &d->slots[i]);
}

/* may a held batch of s use guest memory m? Conservative: m was stamped (get(), a command being recorded resolved a
   buffer, image or view on it) at or after the oldest CB_BEGIN among the held command buffers, or a held present
   names an image on m. */
int held_uses_mem(const struct slot *s, const struct mem *m)
{
	uint64_t oldest = UINT64_MAX;
	for (const struct held *e = s->held; e; e = e->next) {
		if (e->kind == HE_PRESENT && e->img->u.img->mem == m)
			return 1;
		if (e->kind == HE_SUBMIT)
			for (uint32_t i = 0; i < e->ncb; i++)
				if (e->cbo[i]->u.cb.begin_seq < oldest)
					oldest = e->cbo[i]->u.cb.begin_seq;
	}
	return oldest != UINT64_MAX && m->use_seq >= oldest;
}

/* must a MEMORY_INVALIDATE of memory id wait for s's held work? Only a shadow copy that held work may use: its
   copy-out would miss what that work writes. Zero-copy imports and device memory have no copy-out (op_memory_range
   returns early), and an unknown id or type is reported by op_memory_range: neither waits. */
int held_inval_waits(struct slot *s, uint32_t id)
{
	struct obj *o = objtab_get(&s->tab, id);
	return o && o->type == OT_MEM && o->u.mem->kind == MEM_GUEST_SHADOW && held_uses_mem(s, o->u.mem);
}

static int depends_on(const struct obj *o, const struct mem *m)
{
	return (o->type == OT_BUF && o->u.buf.mem == m) || (o->type == OT_IMG && o->u.img->mem == m) ||
	       (o->type == OT_VIEW && o->u.view.img->mem == m);
}

/* K_MEMORY_RELEASE of m, no held batch using it, after the wait for all queued work: the destroys of m's dependents
   still queued behind held batches run now (no queued or held work uses them), so no object bound to the pages is
   left once the kernel reuses them */
static void held_destroy_dependents(struct umgpu_dev *d, struct slot *s, const struct mem *m)
{
	struct held **pp = &s->held;
	while (*pp) {
		struct held *e = *pp;
		if (e->kind == HE_DEFER && e->df->kind == DF_DESTROY_OBJ && depends_on(e->df->obj, m)) {
			*pp = e->next;
			s->ndefer--;
			s->held_bytes -= e->bytes;
			destroy_obj(d, e->df->obj);
			free(e->df);
			free(e);
			continue;
		}
		pp = &e->next;
	}
	s->held_tail = pp;
}

/* ------------------------------------------------------------------ slots */
/* d->lock held, in slot_close before the slot's objects and pool go. Deferred entries must not outlive them: the
   completer may not have run them yet (slot_close can take the lock first), and after a loss it never will. A present
   no longer signals the slot's semaphore. With pool_goes, DF_FREE_CB entries of the slot's pool are dropped:
   destroying the pool frees their command buffers. */
static void slot_deferred_drop(struct umgpu_dev *d, struct slot *s, int pool_goes)
{
	struct deferred **pp = &d->deferred;
	while (*pp) {
		struct deferred *df = *pp;
		if (df->kind == DF_PRESENT && df->slot == s->idx)
			df->signal_sem = VK_NULL_HANDLE;
		if (pool_goes && s->pool && df->kind == DF_FREE_CB && df->pool == s->pool) {
			*pp = df->next;
			free(df->obj);   /* a CB destroyed while held work pointed at it (op_destroy) */
			free(df);
			continue;
		}
		pp = &df->next;
	}
	d->deferred_tail = pp;
}

/* 0, or -DE_IO when the wait for the slot's GPU work failed, timed out or the device is lost (wait_checked). The slot
   is closed either way, except an MTL slot whose backend returned -DE_IO (P-MTL-CTMO): it stays open with its
   imports until the reap. Its objects are destroyed unless the wait gave up on out of memory or a timeout (then they
   are kept, counted). Held work never reached the queue: it is dropped first (counted), so the wait covers only queued
   work. The status stays 0 for it: the client is gone, and an error would make the driver leak every page of the
   slot for nothing. */
static int slot_close(struct umgpu_dev *d, struct slot *s)
{
	uint32_t dropped = held_drop(d, s);
	if (dropped)
		fprintf(stderr, "umgpu: slot %u close: %u held batches dropped (their waits were never met; %llu so far)\n",
		        s->idx, dropped, (unsigned long long)d->held_dropped);
	s->failed = 0;
	if (!s->open)
		return 0;
	if (s->cls == UMGPU_SLOT_CLASS_MTL) {
		/* the metal backend owns the slot's work and memory; it returns after its GPU work finished. -DE_IO
		   (P-MTL-CTMO): its helper may still map the slot's pages (killed, not reaped): the kernel keeps them, and the
		   slot stays open here, so a reopen of the number closes it again first (and fails until the reap). Its
		   imports stay live then, so umgpu_exit_summary still counts them */
		const uint32_t nimports = s->nimports;
		__atomic_store_n(&s->open, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&s->nimports, 0, __ATOMIC_RELAXED);
		pthread_mutex_unlock(&d->lock);
		int rc = d->cfg.mtl->slot_close(d->cfg.mtl_ctx, s->idx);
		pthread_mutex_lock(&d->lock);
		if (rc) {
			/* no record can touch s->nimports meanwhile: the worker serves one at a time */
			__atomic_store_n(&s->nimports, nimports, __ATOMIC_RELAXED);
			__atomic_store_n(&s->open, 1, __ATOMIC_RELEASE);
			return -DE_IO;
		}
		__atomic_store_n(&s->st->open, 0, __ATOMIC_RELEASE);
		return 0;
	}
	/* wait for everything this device submitted (simple and safe) */
	uint64_t want = d->progress_submitted;
	pthread_mutex_unlock(&d->lock);
	VkResult wr = wait_progress_limited(d, want);
	pthread_mutex_lock(&d->lock);
	if (wr == VK_TIMEOUT)   /* this slot fails (it closes, objects kept); the others carry on */
		__atomic_fetch_add(&d->slots_failed, 1, __ATOMIC_RELAXED);
	const int keep = wait_keeps_objects(wr);
	slot_deferred_drop(d, s, !keep);
	for (uint32_t i = 0; i < s->tab.cap; i++) {
		struct obj *o = s->tab.v[i];
		if (o && o != TOMB) {
			if (keep)
				d->leaked_objs++;
			else
				destroy_obj(d, o);
		}
	}
	free(s->tab.v);
	memset(&s->tab, 0, sizeof(s->tab));
	if (s->pool && !keep)
		d->vk.vkDestroyCommandPool(d->dev, s->pool, NULL);
	s->pool = VK_NULL_HANDLE;
	s->cur_cb = NULL;
	__atomic_store_n(&s->open, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&s->nimports, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&s->st->open, 0, __ATOMIC_RELEASE);
	return wait_checked(d, s, "close", wr);
}

static int slot_open(struct umgpu_dev *d, struct slot *s, uint32_t cls, uint32_t pid)
{
	if (cls != UMGPU_SLOT_CLASS_VK && cls != UMGPU_SLOT_CLASS_MTL)
		return -DE_INVAL;
	if (cls == UMGPU_SLOT_CLASS_MTL && !d->cfg.mtl)
		return -DE_NODEV;
	if (cls == UMGPU_SLOT_CLASS_VK && (d->lost || atomic_load(&d->stalled)))
		return -DE_IO;   /* no new VK work, and no new imports to leak (umgpu_internal.h: lost, stalled) */
	if (s->open) {
		int rc = slot_close(d, s);   /* the kernel reopened an open slot: the old owner's work must be done */
		if (rc)
			return rc;
	}
	s->cls = cls;
	s->lost_reported = 0;
	s->failed = 0;
	s->ring_stalled = 0;
	struct geom g;
	compute_geom(&d->cfg, &g);
	uint8_t *base = (uint8_t *)d->env.shm + d->hdr->slot_offset + (uint64_t)s->idx * d->hdr->slot_size;
	memset(base, 0, sizeof(struct umgpu_slot_status));
	s->st = (struct umgpu_slot_status *)base;
	ring_init(&s->cmd, base + g.cmd_off, g.cmd);
	ring_init(&s->resp, base + g.resp_off, g.resp);
	if (cls == UMGPU_SLOT_CLASS_MTL) {
		struct umgpu_mtl_slot_info si = { .slot = s->idx, .pid = pid, .dev = d, .env = &d->env, .st = s->st,
			.pa = d->env.shm_pa + d->hdr->slot_offset + (uint64_t)s->idx * d->hdr->slot_size, .len = g.slot_size,
			.cmd_off = g.cmd_off, .resp_off = g.resp_off, .cmd_size = g.cmd, .resp_size = g.resp };
		pthread_mutex_unlock(&d->lock);
		int rc = d->cfg.mtl->slot_open(d->cfg.mtl_ctx, &si);
		pthread_mutex_lock(&d->lock);
		if (rc)
			return rc;
		s->resp_dropped = 0;
		__atomic_store_n(&s->open, 1, __ATOMIC_RELEASE);
		__atomic_store_n(&s->st->open, 1, __ATOMIC_RELEASE);
		return 0;
	}
	VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = d->qfam };
	if (d->vk.vkCreateCommandPool(d->dev, &pci, NULL, &s->pool) != VK_SUCCESS)
		return -DE_NOMEM;
	__atomic_store_n(&s->open, 1, __ATOMIC_RELEASE);
	s->resp_dropped = 0;
	__atomic_store_n(&s->st->open, 1, __ATOMIC_RELEASE);
	return 0;
}

/* ------------------------------------------------------------------ ring consumption */
/* Copy the next record out of shared memory. Returns size, 0 if empty, <0 on a malformed ring. */
static int ring_take(struct ring_view *r, uint8_t *buf, uint32_t *consumed)
{
	for (;;) {
		uint32_t tail = r->hdr->tail;
		uint32_t head = __atomic_load_n(&r->hdr->head, __ATOMIC_ACQUIRE);
		uint32_t avail = head - tail;
		if (avail == 0)
			return 0;
		if (avail > r->size || avail < 8 || (tail & 7))
			return -1;
		uint32_t off = tail & (r->size - 1);
		struct umgpu_rec_hdr h;
		memcpy(&h, r->data + off, sizeof(h));
		if (h.size < 8 || (h.size & 7) || h.size > avail || h.size > r->size - off)
			return -1;
		if (h.op == UMGPU_OP_PAD) {
			__atomic_store_n(&r->hdr->tail, tail + h.size, __ATOMIC_RELEASE);
			*consumed += h.size;
			continue;
		}
		if (h.size > r->size / 2)
			return -1;
		memcpy(buf, r->data + off, h.size);
		((struct umgpu_rec_hdr *)buf)->size = h.size;   /* use the validated size */
		return (int)h.size;
	}
}

static void ring_release(struct ring_view *r, uint32_t n)
{
	__atomic_store_n(&r->hdr->tail, r->hdr->tail + n, __ATOMIC_RELEASE);
}

/* P-MTLT1 (measurement only): a kernel record answered >= UMGPU_KREC_SLOW_MS after its doorbell prints one line with
   op, slot, bytes (imports), the host's answer and times; nothing else changes and faster records print nothing.
   Times are CLOCK_MONOTONIC (the host-wide clock, so a load sampler on the host can line up with them):
     bell   the earliest kernel doorbell not yet taken when the record was taken (umgpu_notify). A record published
            before an earlier one was taken shares that one's bell, so "waited" is an upper bound;
     taken  when process_kring copied it from the ring (the worker had finished the records before it);
     hook   the MTL backend call (umtl: sent to metald, until its ACK) or the slot close, with the device lock dropped;
     answered  kring_done moved: the kernel sees the answer from here. */
#define UMGPU_KREC_SLOW_MS 1000u

static uint64_t krec_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void krec_slow_line(uint32_t op, uint32_t slot, uint64_t bytes, int rc, uint64_t bell, uint64_t taken,
                           uint64_t hs, uint64_t he, uint64_t end)
{
	if (end < bell || end - bell < UMGPU_KREC_SLOW_MS * 1000000ull)
		return;
	char hk[64] = "no hook";
	if (hs && he >= hs)
		snprintf(hk, sizeof(hk), "hook +%.1f..+%.1f", (double)(hs - bell) / 1e6, (double)(he - bell) / 1e6);
	fprintf(stderr, "umgpu: slow kernel record: op %#x slot %u bytes %llu rc %d: bell %llu.%03llu ms mono, taken +%.1f, "
	        "%s, answered +%.1f ms\n", op, slot, (unsigned long long)bytes, rc, (unsigned long long)(bell / 1000000ull),
	        (unsigned long long)(bell / 1000ull % 1000ull), (double)(taken - bell) / 1e6, hk, (double)(end - bell) / 1e6);
}

/* One kernel record, executed now (d->lock held; hooks run with it dropped). s: its slot, NULL if the index is out of
   range. Returns the record's status; *hs / *he: the hook's start and end (0 = no hook). Live-import counting is the
   caller's (krec_account). */
static int krec_exec(struct umgpu_dev *d, struct slot *s, const uint8_t *buf, int n, uint64_t *hs, uint64_t *he)
{
	const struct umgpu_rec_hdr *h = (const void *)buf;
	int rc = 0;
	switch (h->op) {
	case UMGPU_OP_K_SLOT_OPEN:
		rc = (s && n >= (int)sizeof(struct umgpu_k_slot_open))
		     ? slot_open(d, s, ((const struct umgpu_k_slot_open *)(const void *)buf)->slot_class,
		                 ((const struct umgpu_k_slot_open *)(const void *)buf)->pid) : -DE_INVAL;
		break;
	case UMGPU_OP_K_SLOT_CLOSE:
		*hs = krec_now_ns();
		rc = s ? slot_close(d, s) : -DE_INVAL;   /* -DE_IO: the kernel must not reuse the pages */
		*he = krec_now_ns();
		break;
	case UMGPU_OP_K_MEMORY_IMPORT:
		if (s && s->open && s->cls == UMGPU_SLOT_CLASS_MTL && n >= (int)sizeof(struct umgpu_k_memory_import)) {
			rc = memory_check(d, (const void *)buf, (uint32_t)n);
			if (!rc) {
				pthread_mutex_unlock(&d->lock);
				*hs = krec_now_ns();
				rc = d->cfg.mtl->mem_import(d->cfg.mtl_ctx, s->idx, (const void *)buf);
				*he = krec_now_ns();
				pthread_mutex_lock(&d->lock);
			}
			break;
		}
		if (d->lost || atomic_load(&d->stalled)) {
			rc = -DE_IO;   /* lost or stalled: no new imports, so the pages it holds stay bounded */
			break;
		}
		rc = (s && s->open && n >= (int)sizeof(struct umgpu_k_memory_import))
		     ? memory_import(d, s, (const void *)buf, (uint32_t)n) : -DE_INVAL;
		break;
	case UMGPU_OP_K_MEMORY_RELEASE: {
		const struct umgpu_k_memory_release *r = (const void *)buf;
		if (s && s->open && s->cls == UMGPU_SLOT_CLASS_MTL && n >= (int)sizeof(*r)) {
			uint32_t id = r->id;
			pthread_mutex_unlock(&d->lock);
			*hs = krec_now_ns();
			rc = d->cfg.mtl->mem_release(d->cfg.mtl_ctx, s->idx, id);
			*he = krec_now_ns();
			pthread_mutex_lock(&d->lock);
			break;
		}
		struct obj *o = (s && s->open && n >= (int)sizeof(*r) && r->id >= UMGPU_KERNEL_ID_BASE)
		                ? objtab_del(&s->tab, r->id) : NULL;
		if (!o || o->type != OT_MEM) {
			rc = -DE_NOENT;
			if (o) objtab_put(&s->tab, o);
		} else {
			struct mem *m = o->u.mem;
			/* held work is not queued, so the wait below does not cover it: if a held batch may use these pages
			   (held_uses_mem), all of the slot's held work is dropped first and the client told. A correct client
			   does not release memory that unfinished work uses; an unrelated release keeps the held work. */
			if (s->held && held_uses_mem(s, m)) {
				uint32_t nd = held_drop(d, s);
				slot_error(d, s, DE_IO, 0, UMGPU_OP_SUBMIT, r->id);
				fprintf(stderr, "umgpu: slot %u: memory %#x released while held work may use it: %u held batches "
				        "dropped\n", s->idx, r->id, nd);
			}
			/* the kernel unwires the pages once kring_done moves: finish all GPU work that may touch them first */
			uint64_t want = d->progress_submitted;
			pthread_mutex_unlock(&d->lock);
			VkResult wr = wait_progress_limited(d, want);
			pthread_mutex_lock(&d->lock);
			/* dependents whose destroy still waits behind held work: destroyed now, after the queued work, so no
			   object bound to the pages outlives this answer (rather than only keeping m alive) */
			if (wr == VK_SUCCESS && !d->lost && s->held)
				held_destroy_dependents(d, s, m);
			/* after a failed wait, or on a lost device, the shadow may be half written: no copy-out; the kernel
			   keeps the pages (-DE_IO). The host object goes, unless the GPU may still run (out of memory). */
			if (wr == VK_SUCCESS && !d->lost && m->kind == MEM_GUEST_SHADOW && (m->flags & UMGPU_MEMF_COHERENT) &&
			    !(m->flags & UMGPU_MEMF_READONLY))
				guest_copy_out(d, m, 0, m->shadow, m->size);
			if (wait_keeps_objects(wr)) {
				d->leaked_objs++;   /* with its dependents, which still reference it */
			} else {
				revoke_dependents(d, s, m);
				destroy_obj(d, o);   /* frees once deferred destroys of earlier-dropped buffers have run */
			}
			rc = wait_checked(d, s, "memory release", wr);
		}
		break;
	}
	case UMGPU_OP_NOP:
		break;
	default:
		rc = -DE_INVAL;
	}
	return rc;
}

/* umgpu_exit_summary's live imports, after a record's answer */
static void krec_account(struct slot *s, uint32_t op, int rc)
{
	if (s && !rc && op == UMGPU_OP_K_MEMORY_IMPORT)
		__atomic_store_n(&s->nimports, s->nimports + 1, __ATOMIC_RELAXED);
	else if (s && !rc && op == UMGPU_OP_K_MEMORY_RELEASE && s->nimports)
		__atomic_store_n(&s->nimports, s->nimports - 1, __ATOMIC_RELAXED);
}

/* the slot of a kernel record: every kernel record has it at byte 8 */
static struct slot *krec_slot(struct umgpu_dev *d, const uint8_t *buf, int n, uint32_t *si)
{
	*si = n >= 16 ? *(const uint32_t *)(const void *)(buf + 8) : UINT32_MAX;
	return *si < d->nslots ? &d->slots[*si] : NULL;
}

static uint64_t krec_bytes(const uint8_t *buf, int n)
{
	const struct umgpu_rec_hdr *h = (const void *)buf;
	if (h->op == UMGPU_OP_K_MEMORY_IMPORT && n >= (int)sizeof(struct umgpu_k_memory_import))
		return ((const struct umgpu_k_memory_import *)(const void *)buf)->size;
	return 0;
}

/* the kernel-ring doorbell time for a record taken now (P-MTLT1) */
static uint64_t krec_bell(struct umgpu_dev *d, uint64_t *bell, uint64_t taken)
{
	uint64_t b = atomic_exchange(&d->kbell_ns, 0);
	if (b)
		*bell = b;
	if (!*bell || *bell > taken)
		*bell = taken;
	return *bell;
}

static void kring_irq(struct umgpu_dev *d)
{
	__atomic_fetch_or(&d->hdr->irq_slots, 1ull << UMGPU_IRQ_KRING_BIT, __ATOMIC_ACQ_REL);
	if (d->env.raise_irq)
		d->env.raise_irq(d->env.ctx);
}

/* in-order protocol (dev_gpu.h 1.1): one record at a time, answered by kring_done / kring_status */
static void process_kring_sync(struct umgpu_dev *d, uint8_t *buf)
{
	uint32_t pad = 0;
	int n;
	uint64_t bell = 0;
	while ((n = ring_take(&d->kring, buf, &pad)) > 0) {
		uint64_t taken = krec_now_ns(), hs = 0, he = 0;
		krec_bell(d, &bell, taken);
		uint32_t op = ((const struct umgpu_rec_hdr *)(const void *)buf)->op, si;
		struct slot *s = krec_slot(d, buf, n, &si);
		uint64_t bytes = krec_bytes(buf, n);
		int rc = krec_exec(d, s, buf, n, &hs, &he);
		krec_account(s, op, rc);
		if (rc)
			__atomic_store_n(&d->hdr->kring_status, rc, __ATOMIC_RELEASE);
		ring_release(&d->kring, (uint32_t)n);
		__atomic_fetch_add(&d->hdr->kring_done, 1, __ATOMIC_ACQ_REL);
		krec_slow_line(op, si, bytes, rc, bell, taken, hs, he, krec_now_ns());
	}
	if (n < 0) {
		__atomic_store_n(&d->hdr->kring_status, -DE_INVAL, __ATOMIC_RELEASE);
		d->kring.hdr->tail = d->kring.hdr->head;  /* resync */
	}
	kring_irq(d);
}

/* ------------------------------------------------------------------ async kernel records (prom24)
 * dev_gpu.h umgpu_ka_area. The worker takes kernel records while an answer has room, and runs each in its slot's FIFO:
 * the head of a slot runs, the rest wait (copied) behind it, other slots go on. MTL closes and releases start through
 * slot_close_start / mem_release_start and finish when umgpu_kreq_done marks them KQ_DONE (the worker finishes them:
 * the done never runs a record itself). Everything else runs synchronously as in the in-order protocol (phase 1: the
 * VK-class progress waits still hold the worker). Guest values (tag, slot, sizes, ka.tail) are checked before use;
 * a bad tag is refused without an answer, an unknown cookie is ignored, both counted. All under d->lock.
 */
static uint32_t ka_room(struct umgpu_dev *d)
{
	const uint32_t t = __atomic_load_n(&d->hdr->ka.tail, __ATOMIC_ACQUIRE);
	if ((uint32_t)(d->ka_head - t) <= UMGPU_KA_ANSWERS && (uint32_t)(t - d->ka_tail_seen) <= (uint32_t)(d->ka_head - d->ka_tail_seen))
		d->ka_tail_seen = t;
	else if (t != d->ka_bad_tail_val) {   /* counted once per bad value: nothing consumed */
		d->ka_bad_tail_val = t;
		__atomic_fetch_add(&d->ka_bad_tail, 1, __ATOMIC_RELAXED);
	}
	const uint32_t used = (d->ka_head - d->ka_tail_seen) + d->kq_inflight;
	return used < UMGPU_KA_ANSWERS ? UMGPU_KA_ANSWERS - used : 0;
}

/* a tag the kernel may not use now: 0, a record taken and not answered, or an answer not yet consumed */
static int ka_tag_busy(struct umgpu_dev *d, uint16_t tag)
{
	if (!tag)
		return 1;
	for (uint32_t i = 0; i < UMGPU_KA_ANSWERS; i++)
		if (d->kq[i].state != KQ_FREE && d->kq[i].tag == tag)
			return 1;
	for (uint32_t i = d->ka_tail_seen; i != d->ka_head; i++)
		if (__atomic_load_n(&d->hdr->ka.ans[i % UMGPU_KA_ANSWERS].tag, __ATOMIC_RELAXED) == tag)
			return 1;
	return 0;
}

/* answer q and free it. q is its slot's FIFO head (or in none). Room was reserved when it was taken. */
static void kq_finish(struct umgpu_dev *d, struct kreq *q, int rc)
{
	struct slot *s = q->slot < d->nslots ? &d->slots[q->slot] : NULL;
	if (rc > 0)
		rc = -DE_IO;   /* a hook's status is 0 or -DE_* */
	if (s && q->async && q->op == UMGPU_OP_K_SLOT_CLOSE) {
		if (rc) {
			/* P-MTL-CTMO, as slot_close: the helper may still map the pages: the slot stays open with its imports
			   (a reopen closes it again first) and the kernel keeps the pages */
			__atomic_store_n(&s->nimports, q->nimports, __ATOMIC_RELAXED);
			__atomic_store_n(&s->open, 1, __ATOMIC_RELEASE);
			rc = -DE_IO;
		} else {
			__atomic_store_n(&s->st->open, 0, __ATOMIC_RELEASE);
		}
	} else {
		krec_account(s, q->op, rc);
	}
	struct umgpu_ka_answer *a = &d->hdr->ka.ans[d->ka_head % UMGPU_KA_ANSWERS];
	__atomic_store_n(&a->tag, q->tag, __ATOMIC_RELAXED);
	__atomic_store_n(&a->status, rc, __ATOMIC_RELAXED);
	d->ka_head++;
	__atomic_store_n(&d->hdr->ka.head, d->ka_head, __ATOMIC_RELEASE);
	d->ka_posted = 1;
	__atomic_fetch_add(&d->ka_answers, 1, __ATOMIC_RELAXED);
	krec_slow_line(q->op, q->slot, q->bytes, rc, q->bell, q->taken, q->hs, q->he, krec_now_ns());
	if (q->inq) {
		s->kq_head = q->next;
		if (!s->kq_head)
			s->kq_tail = &s->kq_head;
		s->kq_n--;
	}
	free(q->rec);
	memset(q, 0, sizeof(*q));   /* KQ_FREE */
	d->kq_inflight--;
}

/* run q, its slot's FIFO head; buf: the record if q has no copy. Returns 1 if it was answered, 0 if it is pending. */
static int kq_run(struct umgpu_dev *d, struct kreq *q, const uint8_t *buf)
{
	struct slot *s = &d->slots[q->slot];
	const uint8_t *rec = q->rec ? q->rec : buf;
	const struct umgpu_mtl_ops *m = d->cfg.mtl;
	const int is_close = q->op == UMGPU_OP_K_SLOT_CLOSE, is_rel = q->op == UMGPU_OP_K_MEMORY_RELEASE;
	if (q->parked) {
		q->parked = 0;
		d->ka_parked--;
	}
	if (m && s->open && s->cls == UMGPU_SLOT_CLASS_MTL && ((is_close && m->slot_close_start) ||
	    (is_rel && m->mem_release_start && q->n >= sizeof(struct umgpu_k_memory_release)))) {
		const uint32_t id = q->id;   /* taken from the record when it was taken: a parked retry has no record */
		if (is_close) {   /* as slot_close: closed for doorbells and the exit summary while the close runs */
			s->failed = 0;
			q->nimports = s->nimports;
			__atomic_store_n(&s->open, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&s->nimports, 0, __ATOMIC_RELAXED);
		}
		q->cookie = ++d->ka_next_cookie;   /* registered before the call: its done may come first */
		q->state = KQ_STARTING;
		q->async = 1;
		const uint64_t cookie = q->cookie;
		const uint32_t idx = s->idx;
		pthread_mutex_unlock(&d->lock);
		if (!q->hs)
			q->hs = krec_now_ns();   /* the first try: a parked retry keeps it */
		int rc = is_close ? m->slot_close_start(d->cfg.mtl_ctx, idx, cookie)
		                  : m->mem_release_start(d->cfg.mtl_ctx, idx, id, cookie);
		pthread_mutex_lock(&d->lock);
		if (rc == -DE_BUSY && q->state == KQ_STARTING) {
			/* metal's request table is full: nothing pending there. A close or release is never refused: it stays
			   the slot's head, unanswered, and is started again after the next done (kq_retry_parked). The slot is
			   as before the try; the cookie is retired, so a stray done for it is counted, not matched. */
			if (is_close) {
				__atomic_store_n(&s->nimports, q->nimports, __ATOMIC_RELAXED);
				__atomic_store_n(&s->open, 1, __ATOMIC_RELEASE);
			}
			q->state = KQ_QUEUED;
			q->async = 0;
			q->cookie = 0;
			q->parked = 1;
			d->ka_parked++;
			__atomic_fetch_add(&d->ka_busy, 1, __ATOMIC_RELAXED);
			return 0;
		}
		if (rc) {   /* failed at once: no done may follow (one that came anyway is counted, its rc ignored) */
			if (q->state == KQ_DONE) {
				d->ka_done_ready--;
				__atomic_fetch_add(&d->ka_bad_cookies, 1, __ATOMIC_RELAXED);
			}
			q->he = krec_now_ns();
			kq_finish(d, q, rc);
			return 1;
		}
		if (q->state == KQ_DONE) {
			d->ka_done_ready--;
			kq_finish(d, q, q->rc);
			return 1;
		}
		q->state = KQ_STARTED;
		return 0;
	}
	q->state = KQ_STARTING;   /* synchronous: no cookie, umgpu_kreq_done cannot match it */
	int rc = krec_exec(d, s, rec, (int)q->n, &q->hs, &q->he);
	kq_finish(d, q, rc);
	return 1;
}

/* run the queued records of s until one is pending */
static void kq_drain_slot(struct umgpu_dev *d, struct slot *s)
{
	while (s->kq_head && s->kq_head->state == KQ_QUEUED)
		if (!kq_run(d, s->kq_head, NULL))
			break;
}

/* start the slot heads parked on -DE_BUSY again (a done freed a place in metal's table, or a doorbell came) */
static void kq_retry_parked(struct umgpu_dev *d)
{
	for (uint32_t i = 0; d->ka_parked && i < d->nslots; i++) {
		struct slot *s = &d->slots[i];
		if (s->kq_head && s->kq_head->parked)
			kq_drain_slot(d, s);
	}
}

/* finish what umgpu_kreq_done marked, then go on with those slots and with parked ones */
static void kq_finish_done(struct umgpu_dev *d)
{
	int finished = 0;
	for (uint32_t i = 0; d->ka_done_ready && i < UMGPU_KA_ANSWERS; i++) {
		struct kreq *q = &d->kq[i];
		if (q->state != KQ_DONE)
			continue;
		d->ka_done_ready--;
		struct slot *s = &d->slots[q->slot];
		kq_finish(d, q, q->rc);
		kq_drain_slot(d, s);
		finished = 1;
		i = UINT32_MAX;   /* a drained slot may have finished others: rescan (at most UMGPU_KA_ANSWERS times) */
	}
	if (finished)
		kq_retry_parked(d);
}

static void process_kring_async(struct umgpu_dev *d, uint8_t *buf)
{
	kq_finish_done(d);
	kq_retry_parked(d);
	uint32_t pad = 0;
	int n = 0;
	uint64_t bell = 0;
	while ((n = ring_take(&d->kring, buf, &pad)) > 0) {
		/* room is read after the record (ring_take's acquire of head): a kernel that consumed answers before
		   writing it is seen to have. Without room the record stays in the ring, untaken. */
		if (!ka_room(d)) {
			n = 0;
			break;
		}
		const uint64_t taken = krec_now_ns();
		krec_bell(d, &bell, taken);
		const struct umgpu_rec_hdr *h = (const void *)buf;
		const uint16_t tag = h->flags, op = h->op;
		uint32_t si;
		struct slot *s = krec_slot(d, buf, n, &si);
		ring_release(&d->kring, (uint32_t)n);   /* buf holds the copy */
		__atomic_fetch_add(&d->hdr->kring_done, 1, __ATOMIC_ACQ_REL);   /* async: records taken */
		pad = 0;
		if (ka_tag_busy(d, tag)) {
			uint64_t c = __atomic_add_fetch(&d->ka_bad_tags, 1, __ATOMIC_RELAXED);
			if ((c & (c - 1)) == 0)
				fprintf(stderr, "umgpu: kernel record op %#x with tag %u refused (0 or in use; %llu so far)\n", op, tag,
				        (unsigned long long)c);
			continue;
		}
		struct kreq *q = NULL;
		for (uint32_t i = 0; !q && i < UMGPU_KA_ANSWERS; i++)
			if (d->kq[i].state == KQ_FREE)
				q = &d->kq[i];   /* ka_room > 0: one is free */
		q->tag = tag;
		q->op = op;
		q->n = (uint32_t)n;
		q->slot = UINT32_MAX;
		q->state = KQ_QUEUED;
		q->bell = bell;
		q->taken = taken;
		q->bytes = krec_bytes(buf, n);
		if (op == UMGPU_OP_K_MEMORY_RELEASE && n >= (int)sizeof(struct umgpu_k_memory_release))
			q->id = ((const struct umgpu_k_memory_release *)(const void *)buf)->id;
		d->kq_inflight++;
		const int slotted = s && (op == UMGPU_OP_K_SLOT_OPEN || op == UMGPU_OP_K_SLOT_CLOSE ||
		                          op == UMGPU_OP_K_MEMORY_IMPORT || op == UMGPU_OP_K_MEMORY_RELEASE);
		if (!slotted) {   /* NOP, bad slot or op: answered now, as in-order */
			q->state = KQ_STARTING;
			kq_finish(d, q, krec_exec(d, s, buf, n, &q->hs, &q->he));
			continue;
		}
		q->slot = si;
		if (s->kq_n >= UMGPU_KA_SLOT_QUEUE) {   /* a correct kernel never gets here (it keeps the same bound) */
			__atomic_fetch_add(&d->ka_slot_full, 1, __ATOMIC_RELAXED);
			kq_finish(d, q, -DE_BUSY);
			continue;
		}
		if (s->kq_n) {
			q->rec = malloc((size_t)n);
			if (!q->rec) {
				kq_finish(d, q, -DE_NOMEM);
				continue;
			}
			memcpy(q->rec, buf, (size_t)n);
			__atomic_fetch_add(&d->ka_queued, 1, __ATOMIC_RELAXED);
		}
		if (!s->kq_tail)
			s->kq_tail = &s->kq_head;
		*s->kq_tail = q;
		s->kq_tail = &q->next;
		s->kq_n++;
		q->inq = 1;
		if (s->kq_head == q && kq_run(d, q, buf))
			kq_drain_slot(d, s);   /* empty: q was alone */
		kq_finish_done(d);
	}
	if (n < 0) {   /* malformed ring: nothing to answer by tag; resync */
		__atomic_fetch_add(&d->ka_bad_tags, 1, __ATOMIC_RELAXED);
		d->kring.hdr->tail = d->kring.hdr->head;
	}
	if (d->ka_posted) {
		d->ka_posted = 0;
		kring_irq(d);
	}
}

static void process_kring(struct umgpu_dev *d, uint8_t *buf)
{
	if (!d->ka_latched) {
		/* the mode is the kernel's choice at its first record: it stores ka.enable before publishing it */
		const uint32_t head = __atomic_load_n(&d->kring.hdr->head, __ATOMIC_ACQUIRE);
		if (head == d->kring.hdr->tail) {   /* an empty doorbell: nothing to latch on (the irq as before) */
			kring_irq(d);
			return;
		}
		d->ka_latched = 1;
		d->ka_mode = d->ka_cap && __atomic_load_n(&d->hdr->ka.enable, __ATOMIC_ACQUIRE) == UMGPU_KA_ENABLE;
		if (d->ka_mode) {
			__atomic_store_n(&d->hdr->ka.active, 1, __ATOMIC_RELEASE);
			fprintf(stderr, "umgpu: kernel ring: async answers (prom24), %u answers, %u per slot\n", UMGPU_KA_ANSWERS,
			        UMGPU_KA_SLOT_QUEUE);
		}
	}
	if (d->ka_mode)
		process_kring_async(d, buf);
	else
		process_kring_sync(d, buf);
}

void umgpu_kreq_done(struct umgpu_dev *d, uint64_t cookie, int rc)
{
	if (!d)
		return;
	pthread_mutex_lock(&d->lock);
	struct kreq *q = NULL;
	for (uint32_t i = 0; cookie && !q && i < UMGPU_KA_ANSWERS; i++)
		if ((d->kq[i].state == KQ_STARTING || d->kq[i].state == KQ_STARTED) && d->kq[i].async &&
		    d->kq[i].cookie == cookie)
			q = &d->kq[i];
	if (!q) {
		uint64_t c = __atomic_add_fetch(&d->ka_bad_cookies, 1, __ATOMIC_RELAXED);
		pthread_mutex_unlock(&d->lock);
		if ((c & (c - 1)) == 0)
			fprintf(stderr, "umgpu: kreq_done for unknown cookie %llu ignored (%llu so far)\n",
			        (unsigned long long)cookie, (unsigned long long)c);
		return;
	}
	q->state = KQ_DONE;
	q->rc = rc;
	q->he = krec_now_ns();
	d->ka_done_ready++;
	atomic_fetch_or(&d->pending, 1ull);
	pthread_cond_signal(&d->work_cv);
	pthread_cond_broadcast(&d->done_cv);
	pthread_mutex_unlock(&d->lock);
}

/* d->lock held, the slot has held work, held_drain just ran: must record h wait in the ring?
   - MEMORY_INVALIDATE (or an EXEC_STREAM holding one) of a shadow copy that held work may use (held_inval_waits):
     "after all previously submitted work" includes that work. Known limit: if the signal it waits for is behind it
     in the ring, only this slot stays stopped (until its close). Other invalidates go on.
   - a record that adds to a full FIFO: waits if something will release held work without this ring: the head is a
     present whose wait is met (held_drain stopped it for the staging budget; the completer resumes it), or a pending
     present of the slot will signal one of its semaphores. Otherwise nothing can (its own SEMAPHORE_SIGNAL would be
     behind it): the slot fails.
   Known limit: the FIFO is per slot. A batch that waits for a value a later batch of the same slot signals keeps both
   held until close (before held work existed that stopped every client). Several queues with a shared event in one
   slot would need a FIFO per queue. */
static int held_must_wait(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	int kind = HE_SUBMIT;
	switch (h->op) {
	case UMGPU_OP_MEMORY_INVALIDATE: {
		const struct umgpu_memory_range *r = (const void *)h;
		return h->size >= sizeof(*r) && held_inval_waits(s, r->mem);
	}
	case UMGPU_OP_EXEC_STREAM:
		if (stream_has_invalidate(d, s, h))
			return 1;
		break;
	case UMGPU_OP_DESTROY:
		kind = HE_DEFER;
		break;
	case UMGPU_OP_SUBMIT: case UMGPU_OP_PRESENT:
		break;
	default:
		return 0;
	}
	if (!held_full(s, kind))
		return 0;
	if (s->held->kind == HE_PRESENT && held_covered(d, s->held->w, s->held->nwait))
		return 1;
	if (held_present_pending(d, s))
		return 1;
	slot_fail(d, s, DE_NOMEM, 0);
	return 0;
}

static void process_slot(struct umgpu_dev *d, struct slot *s)
{
	if (!s->open)
		return;
	if (s->cls == UMGPU_SLOT_CLASS_MTL) {
		/* not ours to decode (P-MTL6); umgpu_notify normally forwards these doorbells without the worker */
		d->cfg.mtl->doorbell(d->cfg.mtl_ctx, s->idx);
		return;
	}
	if (s->held)
		held_drain(d, s);
	uint32_t pad = 0;
	int n;
	while ((n = ring_take(&s->cmd, s->rec, &pad)) > 0) {
		s->pos = s->st->cmd_done + pad;
		const struct umgpu_rec_hdr *h = (const struct umgpu_rec_hdr *)s->rec;
		/* with held work, a record that must wait for it stays in the ring (not released, cmd_done stays): held_drain
		   resumes the slot. Only this slot stops. */
		if (s->held && !d->lost && !s->failed && held_must_wait(d, s, h)) {
			s->ring_stalled = 1;
			break;
		}
		/* lost: drain without executing, so an open client cannot grow objects, deferred entries or submits that
		   never finish; it hears DEVICE_LOST once. failed: drained too, its error was posted once (slot_fail) */
		if (!d->lost && !s->failed)
			exec_record(d, s, h, 0);
		else if (d->lost && !s->lost_reported) {
			s->lost_reported = 1;
			slot_error(d, s, DE_IO, VK_ERROR_DEVICE_LOST, ((const struct umgpu_rec_hdr *)s->rec)->op, 0);
		}
		ring_release(&s->cmd, (uint32_t)n);
		s->st->cmd_done += pad + (uint32_t)n;
		pad = 0;
	}
	s->st->cmd_done += pad;
	if (n < 0) {
		slot_error(d, s, DE_INVAL, 0, 0, 0);
		s->cmd.hdr->tail = s->cmd.hdr->head;
	}
}

static void *worker_main(void *arg)
{
	struct umgpu_dev *d = arg;
	uint8_t *kbuf = malloc(d->kring.size / 2 + 8);
	pthread_mutex_lock(&d->lock);
	while (!atomic_load(&d->stop)) {
		uint64_t p = atomic_exchange(&d->pending, 0);
		if (!p) {
			d->busy = 0;
			pthread_cond_broadcast(&d->done_cv);
			pthread_cond_wait(&d->work_cv, &d->lock);
			continue;
		}
		d->busy = 1;
		if (p & 1)
			process_kring(d, kbuf);
		for (uint32_t i = 0; i < d->nslots; i++)
			if (p & (1ull << (i + 1)))
				process_slot(d, &d->slots[i]);
	}
	pthread_mutex_unlock(&d->lock);
	free(kbuf);
	return NULL;
}

/* ------------------------------------------------------------------ completion */
static void run_deferred(struct umgpu_dev *d, struct deferred *df)
{
	struct umgpu_vk *vk = &d->vk;
	switch (df->kind) {
	case DF_FREE_CB:
		vk->vkFreeCommandBuffers(d->dev, df->pool, 1, &df->cb);
		free(df->obj);   /* set only for a CB destroyed while held work pointed at it (op_destroy) */
		break;
	case DF_DESTROY_OBJ:
		destroy_obj(d, df->obj);
		break;
	case DF_SHADOW_OUT:
		if (df->slot < d->nslots && d->slots[df->slot].open)
			shadow_sync(d, &d->slots[df->slot], 1);
		break;
	case DF_PRESENT:
		if (d->cfg.present)
			d->cfg.present(d->cfg.present_ctx, df->display, df->plane, df->map, df->w, df->h, df->stride, df->fmt);
		if (df->signal_sem) {
			VkSemaphoreSignalInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = df->signal_sem,
			                             .value = df->signal_value };
			vk->vkSignalSemaphore(d->dev, &si);
		}
		/* fallthrough */
	case DF_FREE_STAGING:
		if (df->cb)
			vk->vkFreeCommandBuffers(d->dev, df->pool, 1, &df->cb);
		if (df->map)
			vk->vkUnmapMemory(d->dev, df->bmem);
		if (df->buf)
			vk->vkDestroyBuffer(d->dev, df->buf, NULL);
		if (df->bmem)
			vk->vkFreeMemory(d->dev, df->bmem, NULL);
		d->staging_bytes -= df->staging;
		break;
	}
}

void mirror_fences(struct umgpu_dev *d)
{
	for (uint32_t si = 0; si < d->nslots; si++) {
		struct slot *s = &d->slots[si];
		if (!s->open)
			continue;
		int changed = 0;
		for (uint32_t i = 0; i < s->tab.cap; i++) {
			struct obj *o = s->tab.v[i];
			if (!o || o == TOMB || o->type != OT_SEM)
				continue;
			uint64_t v = 0;
			if (d->vk.vkGetSemaphoreCounterValue(d->dev, o->u.sem.vk, &v) != VK_SUCCESS)
				continue;
			volatile uint64_t *f = &s->st->timeline[o->u.sem.fence_index];
			if (*f != v) {
				__atomic_store_n(f, v, __ATOMIC_RELEASE);
				changed = 1;
			}
		}
		/* dev_gpu.h 1.1: interrupt only a slot with a kernel waiter (timeline stores above, then this load) */
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (changed && __atomic_load_n(&s->st->waiters, __ATOMIC_SEQ_CST))
			__atomic_fetch_or(&d->hdr->irq_slots, 1ull << si, __ATOMIC_ACQ_REL);
	}
}

static void *completer_main(void *arg)
{
	struct umgpu_dev *d = arg;
	pthread_mutex_lock(&d->lock);
	while (!atomic_load(&d->stop)) {
		int ready = 0;
		for (struct deferred *df = d->deferred; df; df = df->next)
			if (df->at <= d->progress_done)
				ready = 1;
		uint64_t target = d->progress_submitted;
		/* lost: work past progress_done never completes, so only already-ready deferred actions still run */
		if (!ready && (target == d->progress_done || d->lost)) {
			pthread_cond_wait(&d->done_cv, &d->lock);
			continue;
		}
		uint64_t v = d->progress_done;
		if (!d->lost) {
			pthread_mutex_unlock(&d->lock);
			VkResult wr = target > v ? wait_progress(d, v + 1, 20000000ull) : VK_SUCCESS;
			uint64_t nv = v;
			VkResult gr = d->vk.vkGetSemaphoreCounterValue(d->dev, d->progress, &nv);
			pthread_mutex_lock(&d->lock);
			if (gr == VK_SUCCESS)
				v = nv;
			if ((gr != VK_SUCCESS || (wr != VK_SUCCESS && wr != VK_TIMEOUT)) && !d->lost) {
				/* the work in (v, target] never completes: say so once and stop polling (a lost device returns
				   the 20 ms wait at once, so this loop spun). Kernel timeline waiters see device_lost. */
				mark_lost(d);
				fprintf(stderr, "umgpu: GPU progress lost (wait vk %d, counter vk %d): work %llu..%llu marked failed, "
				        "no more completion polling\n", (int)wr, (int)gr, (unsigned long long)v + 1,
				        (unsigned long long)target);
			}
		}
		const int moved = v != d->progress_done;
		d->progress_done = v;
		if (atomic_load(&d->stalled) && v != atomic_load(&d->stall_at)) {
			atomic_store(&d->stalled, 0);   /* progress again: waits, VK opens and imports work again */
			fprintf(stderr, "umgpu: GPU progress moved again (%llu -> %llu): stall over\n",
			        (unsigned long long)atomic_load(&d->stall_at), (unsigned long long)v);
		}
		/* run ready deferred actions in submission order */
		struct deferred **pp = &d->deferred, *rdy = NULL, **rt = &rdy;
		while (*pp) {
			struct deferred *df = *pp;
			if (df->at <= v) {
				*pp = df->next;
				df->next = NULL;
				*rt = df;
				rt = &df->next;
			} else {
				pp = &df->next;
			}
		}
		d->deferred_tail = pp;
		const int ran = rdy != NULL;
		while (rdy) {
			struct deferred *df = rdy;
			rdy = df->next;
			run_deferred(d, df);
			free(df);
		}
		mirror_fences(d);
		for (uint32_t i = 0; i < d->nslots; i++)
			if (d->slots[i].open)
				d->slots[i].st->submits_done = v;
		if (moved || ran)
			held_kick(d);   /* progress, or a present's signal: held work may go now */
		pthread_cond_broadcast(&d->done_cv);
		uint64_t irq = __atomic_load_n(&d->hdr->irq_slots, __ATOMIC_ACQUIRE);
		if (irq && d->env.raise_irq) {
			pthread_mutex_unlock(&d->lock);
			d->env.raise_irq(d->env.ctx);
			pthread_mutex_lock(&d->lock);
		}
	}
	pthread_mutex_unlock(&d->lock);
	return NULL;
}

/* ------------------------------------------------------------------ public */
/*
 * Boot time: Vulkan instance + device creation (lavapipe: 120-170 ms, boots 43-44) used to run inside gpu_open,
 * i.e. while the guest's UMGPU start waited. umgpu_prewarm() starts it on a host thread at module install, in
 * parallel with the kernel's own boot; umgpu_create() then only joins it. Without a prewarm (unit tests, or
 * prewarm=0) umgpu_create initialises inline as before.
 */
static struct {
	pthread_t th;
	int started;
	struct umgpu_dev *d;
	int rc;
	const char *why;
	double ms;
} g_pre;

static double ms_since(const struct timespec *a)
{
	struct timespec b;
	clock_gettime(CLOCK_MONOTONIC, &b);
	return (double)(b.tv_sec - a->tv_sec) * 1e3 + (double)(b.tv_nsec - a->tv_nsec) / 1e6;
}

static void apply_env_overrides(struct umgpu_dev *d)
{
	const char *fs = getenv("UMGPU_FORCE_SHADOW");
	if (fs && *fs == '1')
		d->cfg.force_shadow = 1;
}

static void *prewarm_main(void *arg)
{
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	g_pre.rc = umgpu_vk_init((struct umgpu_dev *)arg, &g_pre.why);
	g_pre.ms = ms_since(&t0);
	return NULL;
}

int umgpu_prewarm(const struct umgpu_config *cfg)
{
	if (g_pre.started)
		return 0;
	struct umgpu_dev *d = calloc(1, sizeof(*d));
	if (!d)
		return -ENOMEM;
	d->cfg = *cfg;
	apply_env_overrides(d);
	g_pre.d = d;
	if (pthread_create(&g_pre.th, NULL, prewarm_main, d)) {
		free(d);
		g_pre.d = NULL;
		return -EAGAIN;
	}
	g_pre.started = 1;
	return 0;
}

static int same_vk_cfg(const struct umgpu_config *a, const struct umgpu_config *b)
{
	return a->validation == b->validation && a->force_shadow == b->force_shadow &&
	       ((!a->device_match && !b->device_match) ||
	        (a->device_match && b->device_match && !strcmp(a->device_match, b->device_match)));
}

int umgpu_create(const struct umdev_env *env, const struct umgpu_config *cfg, struct umgpu_dev **out, const char **why)
{
	static const char *dummy;
	if (!why)
		why = &dummy;
	struct timespec c0, c1, c2;   /* boot-time cost: Vulkan init vs the rest (gpu STATUS round 7) */
	clock_gettime(CLOCK_MONOTONIC, &c0);
	struct geom g;
	if (compute_geom(cfg, &g)) {
		*why = "bad ring geometry";
		return -EINVAL;
	}
	if (!env->shm || env->shm_size < g.total) {
		*why = "shared window too small";
		return -EINVAL;
	}
	struct umgpu_dev *d = NULL;
	int vkr;
	double vk_ms;
	const char *how = "inline";
	if (g_pre.started) {
		pthread_join(g_pre.th, NULL);   /* usually long finished: it started with the host */
		g_pre.started = 0;
		d = g_pre.d;
		g_pre.d = NULL;
		struct umgpu_config want = *cfg;
		struct umgpu_dev tmp;
		memset(&tmp, 0, sizeof(tmp));
		tmp.cfg = want;
		apply_env_overrides(&tmp);
		if (!same_vk_cfg(&d->cfg, &tmp.cfg) || g_pre.rc) {
			umgpu_vk_fini(d);   /* config changed since install, or it failed: start over inline */
			free(d);
			d = NULL;
		} else {
			how = "prewarmed at host start";
		}
	}
	if (d) {
		vkr = 0;
		vk_ms = g_pre.ms;
	} else {
		d = calloc(1, sizeof(*d));
		if (!d)
			return -ENOMEM;
		d->cfg = *cfg;
		apply_env_overrides(d);
		struct timespec v0;
		clock_gettime(CLOCK_MONOTONIC, &v0);
		vkr = umgpu_vk_init(d, why);
		vk_ms = ms_since(&v0);
	}
	clock_gettime(CLOCK_MONOTONIC, &c1);
	d->env = *env;
	d->cfg = *cfg;
	apply_env_overrides(d);
	d->deferred_tail = &d->deferred;
	d->next_token = ((uint64_t)(uintptr_t)d << 16) ^ (uint64_t)time(NULL) << 32;
	pthread_mutex_init(&d->lock, NULL);
	pthread_cond_init(&d->work_cv, NULL);
	pthread_cond_init(&d->done_cv, NULL);
	if (vkr) {
		umgpu_vk_fini(d);
		free(d);
		return -ENODEV;
	}
	d->nslots = g.nslots;
	d->hdr = env->shm;
	memset(d->hdr, 0, UMGPU_SLOT_ALIGN);
	struct umgpu_shm_header *h = d->hdr;
	h->magic = UMGPU_MAGIC;
	h->version_major = UMGPU_VERSION_MAJOR;
	h->version_minor = UMGPU_VERSION_MINOR;
	h->header_size = sizeof(*h);
	h->nslots = g.nslots;
	h->slot_size = g.slot_size;
	h->slot_offset = g.slot_off;
	h->kring_offset = g.kring_off;
	h->slot_cmd_offset = g.cmd_off;
	h->slot_resp_offset = g.resp_off;
	h->slot_user_size = g.slot_size;
	h->caps = UMGPU_CAP_SHADOW_MEMORY | UMGPU_CAP_TIMELINE | UMGPU_CAP_DYNAMIC_RENDERING | UMGPU_CAP_EXTENDED_DYN_STATE |
	          (d->has_host_import ? UMGPU_CAP_EXTERNAL_HOST_MEMORY : 0) | (d->has_push_desc ? UMGPU_CAP_PUSH_DESCRIPTORS : 0) |
	          (cfg->present ? UMGPU_CAP_PRESENT : 0);
	/* prom24: offered unless UMGPU_NO_KRING_ASYNC=1 (the old-host leg of the four-pair test) */
	const char *nka = getenv("UMGPU_NO_KRING_ASYNC");
	d->ka_cap = !(nka && nka[0] == '1');
	if (d->ka_cap) {
		h->caps |= UMGPU_CAP_KRING_ASYNC;
		h->ka.nans = UMGPU_KA_ANSWERS;
	}
	const VkPhysicalDeviceLimits *L = &d->props.limits;
	h->vk_api_version = d->props.apiVersion;
	h->vk_vendor_id = d->props.vendorID;
	h->vk_device_id = d->props.deviceID;
	h->vk_driver_version = d->props.driverVersion;
	for (uint32_t i = 0; i < d->memprops.memoryHeapCount; i++)
		if (d->memprops.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
			h->device_local_bytes += d->memprops.memoryHeaps[i].size;
	h->max_image_dim_2d = L->maxImageDimension2D;
	h->max_image_dim_3d = L->maxImageDimension3D;
	h->max_image_layers = L->maxImageArrayLayers;
	h->max_push_constants = L->maxPushConstantsSize;
	h->max_bound_sets = L->maxBoundDescriptorSets;
	h->max_per_stage_buffers = L->maxPerStageDescriptorStorageBuffers;
	h->max_per_stage_images = L->maxPerStageDescriptorSampledImages;
	h->max_per_stage_samplers = L->maxPerStageDescriptorSamplers;
	h->min_ubo_align = (uint32_t)L->minUniformBufferOffsetAlignment;
	h->min_ssbo_align = (uint32_t)L->minStorageBufferOffsetAlignment;
	h->min_texel_buffer_align = (uint32_t)L->minTexelBufferOffsetAlignment;
	h->timestamp_period_ps = (uint32_t)(L->timestampPeriod * 1000.0f);
	h->max_compute_wg_invocations = L->maxComputeWorkGroupInvocations;
	memcpy(h->max_compute_wg_size, L->maxComputeWorkGroupSize, sizeof(h->max_compute_wg_size));
	memcpy(h->device_name, d->props.deviceName, sizeof(h->device_name) - 1);
	h->device_name[sizeof(h->device_name) - 1] = 0;
	ring_init(&d->kring, (uint8_t *)env->shm + g.kring_off, g.kr);

	d->slots = calloc(g.nslots, sizeof(*d->slots));
	for (uint32_t i = 0; i < g.nslots; i++) {
		struct slot *s = &d->slots[i];
		s->idx = i;
		s->kq_tail = &s->kq_head;
		s->st = (struct umgpu_slot_status *)((uint8_t *)env->shm + g.slot_off + (uint64_t)i * g.slot_size);
		memset(s->st, 0, sizeof(*s->st));
		s->rec = malloc(g.cmd / 2 + 8);
	}
	if (pthread_create(&d->worker, NULL, worker_main, d) || pthread_create(&d->completer, NULL, completer_main, d)) {
		*why = "pthread_create";
		umgpu_destroy(d);
		return -EAGAIN;
	}
	*out = d;
	clock_gettime(CLOCK_MONOTONIC, &c2);
	fprintf(stderr, "umgpu: created in %.1f ms, of which %.1f ms waiting for Vulkan (device init %.1f ms, %s)\n",
	        (double)(c2.tv_sec - c0.tv_sec) * 1e3 + (double)(c2.tv_nsec - c0.tv_nsec) / 1e6,
	        (double)(c1.tv_sec - c0.tv_sec) * 1e3 + (double)(c1.tv_nsec - c0.tv_nsec) / 1e6, vk_ms, how);
	return 0;
}

void umgpu_notify(struct umgpu_dev *d, uint32_t queue)
{
	if (queue > d->nslots)
		return;
	if (queue >= UMGPU_QUEUE_SLOT(0)) {
		/* MTL slots: straight to the metal backend (an eventfd write), no worker wakeup. open/cls are read racily:
		   a doorbell that races with K_SLOT_CLOSE is harmless on both sides. */
		struct slot *s = &d->slots[queue - UMGPU_QUEUE_SLOT(0)];
		if (__atomic_load_n(&s->open, __ATOMIC_ACQUIRE) && __atomic_load_n(&s->cls, __ATOMIC_RELAXED) ==
		    UMGPU_SLOT_CLASS_MTL) {
			d->cfg.mtl->doorbell(d->cfg.mtl_ctx, s->idx);
			return;
		}
	}
	if (queue == UMGPU_QUEUE_KERNEL) {   /* P-MTLT1: the record's arrival, for the slow-record line */
		uint64_t none = 0;
		atomic_compare_exchange_strong(&d->kbell_ns, &none, krec_now_ns());
	}
	atomic_fetch_or(&d->pending, 1ull << queue);
	pthread_mutex_lock(&d->lock);
	pthread_cond_signal(&d->work_cv);
	pthread_mutex_unlock(&d->lock);
}

int umgpu_idle(struct umgpu_dev *d, uint64_t timeout_ns)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	uint64_t end = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec + timeout_ns;
	struct timespec dl = { (time_t)(end / 1000000000ull), (long)(end % 1000000000ull) };
	int rc = 0;
	pthread_mutex_lock(&d->lock);
	/* progress lost: the work past progress_done (and the deferred actions behind it) will not finish */
	while (atomic_load(&d->pending) || d->busy || d->kq_inflight ||   /* prom24: started requests not yet done */
	       (!d->lost && (d->progress_done < d->progress_submitted || d->deferred))) {
		if (pthread_cond_timedwait(&d->done_cv, &d->lock, &dl) == ETIMEDOUT) {
			rc = -ETIMEDOUT;
			break;
		}
	}
	if (!rc && d->lost)
		rc = -EIO;
	pthread_mutex_unlock(&d->lock);
	return rc;
}

void umgpu_slots_irq(struct umgpu_dev *d, uint64_t slot_bits)
{
	slot_bits &= ~(1ull << UMGPU_IRQ_KRING_BIT);
	if (!slot_bits)
		return;
	__atomic_fetch_or(&d->hdr->irq_slots, slot_bits, __ATOMIC_ACQ_REL);
	if (d->env.raise_irq)
		d->env.raise_irq(d->env.ctx);
}

const char *umgpu_device_name(struct umgpu_dev *d)
{
	return d->props.deviceName;
}

/* One line of counts, at most once per device (umgpu_backend.h). Plain loads of fields only ever changed atomically
   (or while the device is created), no d->lock (a stuck slot may hold it), no stdio lock (write(2)), no waits. */
void umgpu_exit_summary(struct umgpu_dev *d, const char *why)
{
	if (!d || __atomic_exchange_n(&d->summary_done, 1, __ATOMIC_ACQ_REL))
		return;
	uint32_t open = 0;
	uint64_t imports = 0;
	for (uint32_t i = 0; d->slots && i < d->nslots; i++) {
		open += __atomic_load_n(&d->slots[i].open, __ATOMIC_RELAXED) != 0;
		imports += __atomic_load_n(&d->slots[i].nimports, __ATOMIC_RELAXED);
	}
	char b[256];
	int n = snprintf(b, sizeof(b), "umgpu: exit summary (%s): held=%llu dropped=%llu timed_out=%llu failed=%llu "
	                 "open_slots=%u live_imports=%llu\n", why ? why : "-",
	                 (unsigned long long)__atomic_load_n(&d->held_total, __ATOMIC_RELAXED),
	                 (unsigned long long)__atomic_load_n(&d->held_dropped, __ATOMIC_RELAXED),
	                 (unsigned long long)atomic_load_explicit(&d->wait_timeouts, memory_order_relaxed),
	                 (unsigned long long)__atomic_load_n(&d->slots_failed, __ATOMIC_RELAXED), open,
	                 (unsigned long long)imports);
	if (n > 0)
		(void)!write(2, b, (size_t)n < sizeof(b) ? (size_t)n : sizeof(b) - 1);
}

/* prom24, at destroy after device_gone (the metal backend completes its requests by then, with -DE_IO if its helper
   is gone): one line of the async counters, and 1 if a started request is still not done. The worker is joined, so
   nothing answers any more: what is left is counted abandoned. */
static int ka_destroy_report(struct umgpu_dev *d)
{
	pthread_mutex_lock(&d->lock);
	uint32_t started = 0;
	for (uint32_t i = 0; i < UMGPU_KA_ANSWERS; i++) {
		started += d->kq[i].state == KQ_STARTING || d->kq[i].state == KQ_STARTED;
		free(d->kq[i].rec);   /* queued copies: never run now */
		d->kq[i].rec = NULL;
	}
	__atomic_store_n(&d->ka_abandoned, d->kq_inflight, __ATOMIC_RELAXED);
	if (d->ka_mode || d->kq_inflight)
		fprintf(stderr, "umgpu: async kernel answers: answers=%llu queued=%llu bad_tags=%llu bad_cookies=%llu "
		        "bad_tail=%llu slot_full=%llu busy=%llu abandoned=%u not_done=%u\n",
		        (unsigned long long)d->ka_answers, (unsigned long long)d->ka_queued, (unsigned long long)d->ka_bad_tags,
		        (unsigned long long)d->ka_bad_cookies, (unsigned long long)d->ka_bad_tail,
		        (unsigned long long)d->ka_slot_full, (unsigned long long)d->ka_busy, d->kq_inflight, started);
	pthread_mutex_unlock(&d->lock);
	return started != 0;
}

void umgpu_destroy(struct umgpu_dev *d)
{
	if (!d)
		return;
	umgpu_exit_summary(d, "device close");   /* first: the teardown below may wait on a stuck GPU */
	const int idle_rc = umgpu_idle(d, 5000000000ull);
	atomic_store(&d->stop, 1);
	pthread_mutex_lock(&d->lock);
	pthread_cond_broadcast(&d->work_cv);
	pthread_cond_broadcast(&d->done_cv);
	pthread_mutex_unlock(&d->lock);
	if (d->worker)
		pthread_join(d->worker, NULL);
	if (d->completer)
		pthread_join(d->completer, NULL);
	VkResult ir = VK_SUCCESS;
	/* vkDeviceWaitIdle has no time limit: after umgpu_idle timed out, or while stalled, it would hang the exit */
	const int skip_idle = idle_rc == -ETIMEDOUT || atomic_load(&d->stalled);
	if (skip_idle)
		ir = VK_TIMEOUT;
	for (int i = 0; d->dev && !skip_idle; i++) {   /* out of memory: retried as in wait_progress */
		ir = d->vk.vkDeviceWaitIdle(d->dev);
		if ((ir != VK_ERROR_OUT_OF_HOST_MEMORY && ir != VK_ERROR_OUT_OF_DEVICE_MEMORY) || i == WAIT_OOM_RETRIES)
			break;
		usleep(10000u << i);
	}
	if (ir != VK_SUCCESS && ir != VK_ERROR_DEVICE_LOST) {
		/* the GPU may still run work on these objects and memory: free none of it (deferred actions, VK slots,
		   exports, the device), leave it to process exit. The threads are joined; Metal slots still close. */
		fprintf(stderr, "umgpu: destroy: device not idle (vk %d), leaving its objects and memory to process exit\n",
		        (int)ir);
		pthread_mutex_lock(&d->lock);
		for (uint32_t i = 0; d->slots && i < d->nslots; i++)
			if (d->slots[i].cls == UMGPU_SLOT_CLASS_MTL)
				(void)slot_close(d, &d->slots[i]);
		pthread_mutex_unlock(&d->lock);
		if (d->cfg.mtl && d->cfg.mtl->device_gone)
			d->cfg.mtl->device_gone(d->cfg.mtl_ctx);
		(void)ka_destroy_report(d);
		return;
	}
	pthread_mutex_lock(&d->lock);
	uint32_t teardown_dropped = 0;
	for (uint32_t i = 0; d->slots && i < d->nslots; i++)
		teardown_dropped += held_drop(d, &d->slots[i]);   /* their destroys join the list run next */
	if (teardown_dropped)   /* after the exit summary line, which counted them as held, not dropped */
		fprintf(stderr, "umgpu: destroy: %u held batches dropped\n", teardown_dropped);
	while (d->deferred) {
		struct deferred *df = d->deferred;
		d->deferred = df->next;
		run_deferred(d, df);
		free(df);
	}
	for (uint32_t i = 0; d->slots && i < d->nslots; i++) {
		(void)slot_close(d, &d->slots[i]);   /* after vkDeviceWaitIdle; nothing is acknowledged any more */
		free(d->slots[i].rec);
	}
	for (uint32_t i = 0; i < d->nexports; i++)
		img_unref(d->exports[i].img);
	pthread_mutex_unlock(&d->lock);
	if (d->cfg.mtl && d->cfg.mtl->device_gone)
		d->cfg.mtl->device_gone(d->cfg.mtl_ctx);
	if (ka_destroy_report(d))
		return;   /* a started request may still be completed: umgpu_kreq_done must find d (left to process exit) */
	free(d->exports);
	free(d->slots);
	umgpu_vk_fini(d);
	free(d);
}
