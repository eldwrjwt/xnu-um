/*
 * UMGPU guest-side encoder: builds include/um/dev_gpu.h records into a linear stream and
 * pushes streams into a ring (single producer). Portable C99, header-only: used by the guest
 * Metal driver bundle (Darwin user space), by the UMGPU kext for the kernel ring, and by the
 * host tests (tests/gpu) to record and replay command streams.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMGPU_ENC_H
#define UMGPU_ENC_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../../../include/um/dev_gpu.h"
#include "umgpu_ring.h"

struct umgpu_stream {
	uint8_t *buf;
	uint32_t len, cap;
	int oom;
};

static inline void *umgpu_rec(struct umgpu_stream *s, uint16_t op, uint32_t size)
{
	size = umgpu_align8(size);
	if (s->oom)
		return NULL;
	if (s->len + size > s->cap) {
		uint32_t nc = s->cap ? s->cap : 4096;
		while (nc < s->len + size)
			nc *= 2;
		uint8_t *nb = (uint8_t *)realloc(s->buf, nc);
		if (!nb) {
			s->oom = 1;
			return NULL;
		}
		s->buf = nb;
		s->cap = nc;
	}
	uint8_t *p = s->buf + s->len;
	memset(p, 0, size);
	struct umgpu_rec_hdr *h = (struct umgpu_rec_hdr *)p;
	h->op = op;
	h->size = size;
	s->len += size;
	return p;
}

#define UMGPU_REC(s, T, op) ((T *)umgpu_rec((s), (op), (uint32_t)sizeof(T)))

static inline void umgpu_stream_free(struct umgpu_stream *s)
{
	free(s->buf);
	memset(s, 0, sizeof(*s));
}

/* ---- helpers for records with trailing data ---- */
static inline int umgpu_enc_shader(struct umgpu_stream *s, uint32_t id, const void *spirv, uint32_t bytes)
{
	struct umgpu_shader_module_create *r = (struct umgpu_shader_module_create *)
		umgpu_rec(s, UMGPU_OP_SHADER_MODULE_CREATE, (uint32_t)sizeof(*r) + bytes);
	if (!r)
		return -1;
	r->id = id;
	r->format = UMGPU_SHADER_SPIRV;
	r->code_size = bytes;
	memcpy(r + 1, spirv, bytes);
	return 0;
}

/* Graphics pipeline: copies *tmpl, appends entry names and vertex arrays and patches offsets. */
static inline int umgpu_enc_graphics_pipeline(struct umgpu_stream *s, const struct umgpu_graphics_pipeline_create *tmpl,
                                              const char *vs_name, const char *fs_name,
                                              const struct umgpu_vtx_binding *vb, uint32_t nvb,
                                              const struct umgpu_vtx_attr *va, uint32_t nva)
{
	uint32_t vsl = (uint32_t)strlen(vs_name), fsl = fs_name ? (uint32_t)strlen(fs_name) : 0;
	uint32_t off_vs = (uint32_t)sizeof(*tmpl);
	uint32_t off_fs = off_vs + vsl;
	uint32_t off_vb = umgpu_align8(off_fs + fsl);
	uint32_t off_va = off_vb + nvb * (uint32_t)sizeof(*vb);
	uint32_t total = off_va + nva * (uint32_t)sizeof(*va);
	uint8_t *p = (uint8_t *)umgpu_rec(s, UMGPU_OP_GRAPHICS_PIPELINE_CREATE, total);
	if (!p)
		return -1;
	uint32_t size = ((struct umgpu_rec_hdr *)p)->size;
	memcpy(p, tmpl, sizeof(*tmpl));
	struct umgpu_graphics_pipeline_create *r = (struct umgpu_graphics_pipeline_create *)p;
	r->h.op = UMGPU_OP_GRAPHICS_PIPELINE_CREATE;
	r->h.size = size;
	memcpy(p + off_vs, vs_name, vsl);
	r->vs.name_off = off_vs;
	r->vs.name_len = vsl;
	if (fs_name) {
		memcpy(p + off_fs, fs_name, fsl);
		r->fs.name_off = off_fs;
		r->fs.name_len = fsl;
	}
	memcpy(p + off_vb, vb, nvb * sizeof(*vb));
	memcpy(p + off_va, va, nva * sizeof(*va));
	r->nvtx_bindings = nvb;
	r->vtx_bindings_off = off_vb;
	r->nvtx_attrs = nva;
	r->vtx_attrs_off = off_va;
	return 0;
}

static inline int umgpu_enc_submit(struct umgpu_stream *s, const uint32_t *cbs, uint32_t ncb,
                                   const struct umgpu_sem_op *waits, uint32_t nwait,
                                   const struct umgpu_sem_op *signals, uint32_t nsignal)
{
	uint32_t cbb = umgpu_align8(ncb * 4);
	struct umgpu_submit *r = (struct umgpu_submit *)umgpu_rec(s, UMGPU_OP_SUBMIT,
		(uint32_t)sizeof(*r) + cbb + (nwait + nsignal) * (uint32_t)sizeof(struct umgpu_sem_op));
	if (!r)
		return -1;
	r->ncb = ncb;
	r->nwait = nwait;
	r->nsignal = nsignal;
	uint8_t *p = (uint8_t *)(r + 1);
	if (ncb)
		memcpy(p, cbs, ncb * 4);
	if (nwait)
		memcpy(p + cbb, waits, nwait * sizeof(*waits));
	if (nsignal)
		memcpy(p + cbb + nwait * sizeof(*waits), signals, nsignal * sizeof(*signals));
	return 0;
}

static inline int umgpu_enc_update_buffer(struct umgpu_stream *s, uint32_t buffer, uint64_t offset,
                                          const void *data, uint32_t size)
{
	struct umgpu_cmd_update_buffer *r = (struct umgpu_cmd_update_buffer *)
		umgpu_rec(s, UMGPU_OP_CMD_UPDATE_BUFFER, (uint32_t)sizeof(*r) + size);
	if (!r)
		return -1;
	r->buffer = buffer;
	r->size = size;
	r->offset = offset;
	memcpy(r + 1, data, size);
	return 0;
}

static inline int umgpu_enc_push_constants(struct umgpu_stream *s, uint32_t layout, uint32_t stages, uint32_t offset,
                                           const void *data, uint32_t size)
{
	struct umgpu_cmd_push_constants *r = (struct umgpu_cmd_push_constants *)
		umgpu_rec(s, UMGPU_OP_CMD_PUSH_CONSTANTS, (uint32_t)sizeof(*r) + size);
	if (!r)
		return -1;
	r->layout = layout;
	r->stages = stages;
	r->offset = offset;
	r->size = size;
	memcpy(r + 1, data, size);
	return 0;
}

#endif
