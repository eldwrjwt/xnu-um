/*
 * UMGPU ring producer (single producer, include/um/dev_gpu.h ring rules). Header-only, no libc:
 * used by the UMGPU kext (kernel ring) and by guest user space (slot command rings).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMGPU_RING_H
#define UMGPU_RING_H

#include <stdint.h>
#include "../../../include/um/dev_gpu.h"

/* ---- ring producer ---- */
struct umgpu_ring_prod {
	struct umgpu_ring_hdr *hdr;
	uint8_t *data;
	uint32_t size;      /* producer's own copy */
};

static inline void umgpu_ring_prod_init(struct umgpu_ring_prod *p, void *ring_hdr)
{
	p->hdr = (struct umgpu_ring_hdr *)ring_hdr;
	p->size = p->hdr->size;
	p->data = (uint8_t *)ring_hdr + p->hdr->data_offset;
}

/* Bytes the record needs including a possible PAD before it; 0 if it can never fit. */
static inline uint32_t umgpu_ring_need(const struct umgpu_ring_prod *p, uint32_t rec_size)
{
	if (rec_size > p->size / 2)
		return 0;
	uint32_t off = p->hdr->head & (p->size - 1);
	return (p->size - off < rec_size) ? rec_size + (p->size - off) : rec_size;
}

static inline uint32_t umgpu_ring_free(const struct umgpu_ring_prod *p)
{
	return p->size - (p->hdr->head - __atomic_load_n(&p->hdr->tail, __ATOMIC_ACQUIRE));
}

/* Write one record if there is room (does not publish). Returns 1 written, 0 no room, -1 too large. */
static inline int umgpu_ring_write(struct umgpu_ring_prod *p, uint32_t *head, const void *rec, uint32_t size)
{
	uint32_t off = *head & (p->size - 1);
	uint32_t pad = (p->size - off < size) ? p->size - off : 0;
	if (size > p->size / 2 || (size & 7))
		return -1;
	if ((uint32_t)(*head - __atomic_load_n(&p->hdr->tail, __ATOMIC_ACQUIRE)) + pad + size > p->size)
		return 0;
	if (pad) {
		struct umgpu_rec_hdr ph = { UMGPU_OP_PAD, 0, pad };
		__builtin_memcpy(p->data + off, &ph, sizeof(ph));
		*head += pad;
		off = 0;
	}
	__builtin_memcpy(p->data + off, rec, size);
	*head += size;
	return 1;
}

static inline void umgpu_ring_publish(struct umgpu_ring_prod *p, uint32_t head)
{
	__atomic_store_n(&p->hdr->head, head, __ATOMIC_RELEASE);
}

/*
 * Push a whole stream: writes as many records as fit, publishes, calls doorbell(ctx), and calls
 * wait(ctx) when the ring is full. Returns 0, or -1 on a malformed stream / too-large record.
 */
static inline int umgpu_ring_push_stream(struct umgpu_ring_prod *p, const uint8_t *buf, uint32_t len,
                                         void (*doorbell)(void *), void (*wait)(void *), void *ctx)
{
	uint32_t off = 0;
	uint32_t head = p->hdr->head;
	while (off < len) {
		struct umgpu_rec_hdr h;
		if (len - off < 8)
			return -1;
		__builtin_memcpy(&h, buf + off, sizeof(h));
		if (h.size < 8 || h.size > len - off)
			return -1;
		int r = umgpu_ring_write(p, &head, buf + off, h.size);
		if (r < 0)
			return -1;
		if (r == 0) {
			umgpu_ring_publish(p, head);
			doorbell(ctx);
			wait(ctx);
			continue;
		}
		off += h.size;
	}
	umgpu_ring_publish(p, head);
	doorbell(ctx);
	return 0;
}

#endif
