/*
 * UMGPU host backend: decoding + validation of user-ring records and execution on Vulkan.
 * Every id, count, offset and enum coming from the guest is checked here; failures become a
 * UMGPU_RESP_ERROR for the slot, never a host crash.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umgpu_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAIL(e, obj) do { slot_error(d, s, (e), 0, h->op, (obj)); return; } while (0)
#define VKFAIL(r, obj) do { slot_error(d, s, DE_IO, (int)(r), h->op, (obj)); return; } while (0)
#define NEED(T) do { if (h->size < sizeof(T)) FAIL(DE_INVAL, 0); } while (0)
#define VK (&d->vk)

/* Every record resolves its objects here, recorded commands included: while a command buffer is being recorded, a
   buffer, image or view it names stamps its guest memory with the slot's recording number (held_uses_mem). Other
   records resolved meanwhile stamp too, which only errs towards "may be used". */
static struct obj *get(struct slot *s, uint32_t id, int type)
{
	struct obj *o = objtab_get(&s->tab, id);
	if (!o || o->type != type)
		return NULL;
	if (s->cur_cb) {
		struct mem *m = type == OT_BUF ? o->u.buf.mem : type == OT_IMG ? o->u.img->mem :
		                type == OT_VIEW ? o->u.view.img->mem : NULL;
		if (m)
			m->use_seq = s->rec_seq;
	}
	return o;
}

static struct obj *newobj(struct slot *s, uint32_t id, int type)
{
	if (id == 0 || id > UMGPU_USER_ID_MAX || objtab_get(&s->tab, id))
		return NULL;
	struct obj *o = calloc(1, sizeof(*o));
	if (o) {
		o->id = id;
		o->type = (uint16_t)type;
		o->slot = (uint16_t)s->idx;
	}
	return o;
}

static void put(struct umgpu_dev *d, struct slot *s, struct obj *o)
{
	if (objtab_put(&s->tab, o)) {
		slot_error(d, s, DE_NOMEM, 0, 0, o->id);
		destroy_obj(d, o);
	}
}

static VkImageAspectFlags format_aspect(VkFormat f)
{
	switch (f) {
	case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT:
		return VK_IMAGE_ASPECT_DEPTH_BIT;
	case VK_FORMAT_S8_UINT:
		return VK_IMAGE_ASPECT_STENCIL_BIT;
	case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
		return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	default:
		return VK_IMAGE_ASPECT_COLOR_BIT;
	}
}

static int enum_ok(uint32_t v, uint32_t max) { return v <= max; }

/* one-shot internal command buffer */
static VkCommandBuffer oneshot_begin(struct umgpu_dev *d)
{
	VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = d->internal_pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
	VkCommandBuffer cb;
	if (VK->vkAllocateCommandBuffers(d->dev, &ai, &cb) != VK_SUCCESS)
		return VK_NULL_HANDLE;
	VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	                                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	VK->vkBeginCommandBuffer(cb, &bi);
	return cb;
}

static int oneshot_submit(struct umgpu_dev *d, VkCommandBuffer cb)
{
	VK->vkEndCommandBuffer(cb);
	uint64_t v;
	int r = submit_batch(d, NULL, &cb, 1, NULL, 0, NULL, 0, &v);
	struct deferred *df = calloc(1, sizeof(*df));
	df->kind = DF_FREE_CB;
	df->cb = cb;
	df->pool = d->internal_pool;
	df->at = r ? d->progress_submitted : v;
	defer(d, df);
	return r;
}

static void global_barrier(struct umgpu_dev *d, VkCommandBuffer cb, VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
                           VkPipelineStageFlags2 ds, VkAccessFlags2 da)
{
	VkMemoryBarrier2 mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = ss, .srcAccessMask = sa,
	                        .dstStageMask = ds, .dstAccessMask = da };
	VkDependencyInfo di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb };
	VK->vkCmdPipelineBarrier2(cb, &di);
}

static void set_default_state(struct umgpu_dev *d, VkCommandBuffer cb)
{
	VK->vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
	VK->vkCmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
	VK->vkCmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
	VK->vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);
	VK->vkCmdSetRasterizerDiscardEnable(cb, VK_FALSE);
	VK->vkCmdSetDepthBiasEnable(cb, VK_FALSE);
	VK->vkCmdSetDepthBias(cb, 0, 0, 0);
	VK->vkCmdSetDepthTestEnable(cb, VK_FALSE);
	VK->vkCmdSetDepthWriteEnable(cb, VK_FALSE);
	VK->vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
	VK->vkCmdSetDepthBoundsTestEnable(cb, VK_FALSE);
	VK->vkCmdSetStencilTestEnable(cb, VK_FALSE);
	VK->vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
	                      VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
	VK->vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
	VK->vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
	VK->vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
	float bc[4] = { 0, 0, 0, 0 };
	VK->vkCmdSetBlendConstants(cb, bc);
}

/* ------------------------------------------------------------------ objects */
static void op_memory_alloc(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_memory_alloc);
	const struct umgpu_memory_alloc *r = (const void *)h;
	if (r->size == 0 || r->size > d->hdr->device_local_bytes + (1ull << 30))
		FAIL(DE_INVAL, r->id);
	struct obj *o = newobj(s, r->id, OT_MEM);
	if (!o)
		FAIL(DE_EXIST, r->id);
	struct mem *m = calloc(1, sizeof(*m));
	int ti = umgpu_find_memtype(d, UINT32_MAX, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
	if (!m || ti < 0) {
		free(m); free(o);
		FAIL(DE_NOMEM, r->id);
	}
	VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r->size,
	                            .memoryTypeIndex = (uint32_t)ti };
	VkResult res = VK->vkAllocateMemory(d->dev, &ai, NULL, &m->vk);
	if (res != VK_SUCCESS) {
		free(m); free(o);
		VKFAIL(res, r->id);
	}
	m->refs = 1;
	m->kind = MEM_DEVICE;
	m->size = r->size;
	m->type_index = (uint32_t)ti;
	o->u.mem = m;
	put(d, s, o);
}

static void op_buffer_create(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_buffer_create);
	const struct umgpu_buffer_create *r = (const void *)h;
	struct obj *mo = get(s, r->mem, OT_MEM);
	if (!mo)
		FAIL(DE_NOENT, r->mem);
	struct mem *m = mo->u.mem;
	if (r->size == 0 || r->offset > m->size || r->size > m->size - r->offset)
		FAIL(DE_INVAL, r->id);
	struct obj *o = newobj(s, r->id, OT_BUF);
	if (!o)
		FAIL(DE_EXIST, r->id);
	VkExternalMemoryBufferCreateInfo ext = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
		.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
	VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.pNext = m->kind == MEM_GUEST_IMPORT ? &ext : NULL, .size = r->size,
		.usage = (r->usage & 0x1ffu) | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE };
	VkResult res = VK->vkCreateBuffer(d->dev, &bi, NULL, &o->u.buf.vk);
	if (res != VK_SUCCESS) {
		free(o);
		VKFAIL(res, r->id);
	}
	VkMemoryRequirements req;
	VK->vkGetBufferMemoryRequirements(d->dev, o->u.buf.vk, &req);
	if (!(req.memoryTypeBits & (1u << m->type_index)) || (r->offset % req.alignment) || req.size > m->size - r->offset) {
		VK->vkDestroyBuffer(d->dev, o->u.buf.vk, NULL);
		free(o);
		FAIL(DE_NOTSUP, r->id);
	}
	res = VK->vkBindBufferMemory(d->dev, o->u.buf.vk, m->vk, r->offset);
	if (res != VK_SUCCESS) {
		VK->vkDestroyBuffer(d->dev, o->u.buf.vk, NULL);
		free(o);
		VKFAIL(res, r->id);
	}
	o->u.buf.size = r->size;
	o->u.buf.mem = m;
	m->refs++;
	put(d, s, o);
}

static void op_image_create(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_image_create);
	const struct umgpu_image_create *r = (const void *)h;
	const VkPhysicalDeviceLimits *L = &d->props.limits;
	if (r->type > VK_IMAGE_TYPE_3D || r->format == 0 || r->format > 1000000000u || !r->width || !r->height || !r->depth ||
	    r->width > L->maxImageDimension2D || r->height > L->maxImageDimension2D || r->depth > L->maxImageDimension3D ||
	    !r->mip_levels || r->mip_levels > 16 || !r->array_layers || r->array_layers > L->maxImageArrayLayers ||
	    !r->samples || r->samples > 64 || (r->samples & (r->samples - 1)))
		FAIL(DE_INVAL, r->id);
	struct obj *mo = NULL;
	if (r->mem && !(mo = get(s, r->mem, OT_MEM)))
		FAIL(DE_NOENT, r->mem);
	struct obj *o = newobj(s, r->id, OT_IMG);
	struct img *im = calloc(1, sizeof(*im));
	if (!o || !im) {
		free(o); free(im);
		FAIL(DE_EXIST, r->id);
	}
	im->refs = 1;
	im->dev = d;
	VkExternalMemoryImageCreateInfo ext = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
		.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
	VkImageCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		.pNext = (mo && mo->u.mem->kind == MEM_GUEST_IMPORT) ? &ext : NULL,
		.flags = ((r->flags & UMGPU_IMAGEF_CUBE) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0) |
		         ((r->flags & UMGPU_IMAGEF_MUTABLE_FORMAT) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0),
		.imageType = (VkImageType)r->type, .format = (VkFormat)r->format,
		.extent = { r->width, r->height, r->depth }, .mipLevels = r->mip_levels, .arrayLayers = r->array_layers,
		.samples = (VkSampleCountFlagBits)r->samples,
		.tiling = (r->flags & UMGPU_IMAGEF_LINEAR) ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL,
		.usage = (r->usage & 0xffu) | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
	VkResult res = VK->vkCreateImage(d->dev, &ci, NULL, &im->vk);
	if (res != VK_SUCCESS) {
		free(o); free(im);
		slot_error(d, s, DE_NOTSUP, res, h->op, r->id);
		return;
	}
	VkMemoryRequirements req;
	VK->vkGetImageMemoryRequirements(d->dev, im->vk, &req);
	if (mo) {
		struct mem *m = mo->u.mem;
		if (!(req.memoryTypeBits & (1u << m->type_index)) || (r->offset % req.alignment) ||
		    r->offset > m->size || req.size > m->size - r->offset)
			res = VK_ERROR_FORMAT_NOT_SUPPORTED;
		else
			res = VK->vkBindImageMemory(d->dev, im->vk, m->vk, r->offset);
	} else {
		int ti = umgpu_find_memtype(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
		if (ti < 0)
			ti = umgpu_find_memtype(d, req.memoryTypeBits, 0, 0);
		VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
		                            .memoryTypeIndex = (uint32_t)ti };
		res = ti < 0 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK->vkAllocateMemory(d->dev, &ai, NULL, &im->own);
		if (res == VK_SUCCESS)
			res = VK->vkBindImageMemory(d->dev, im->vk, im->own, 0);
	}
	if (res != VK_SUCCESS) {
		img_unref(im);
		free(o);
		slot_error(d, s, DE_NOMEM, res, h->op, r->id);
		return;
	}
	if (mo) {
		im->mem = mo->u.mem;
		im->mem->refs++;
	}
	im->format = (VkFormat)r->format;
	im->type = (VkImageType)r->type;
	im->w = r->width; im->h = r->height; im->d = r->depth;
	im->mips = r->mip_levels; im->layers = r->array_layers; im->flags = r->flags;
	im->aspect = format_aspect(im->format);
	/* protocol images live in VK_IMAGE_LAYOUT_GENERAL */
	VkCommandBuffer cb = oneshot_begin(d);
	if (cb) {
		VkImageMemoryBarrier2 ib = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
			.srcStageMask = VK_PIPELINE_STAGE_2_NONE, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
			.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
			.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
			.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.image = im->vk, .subresourceRange = { im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS } };
		VkDependencyInfo di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
		                        .pImageMemoryBarriers = &ib };
		VK->vkCmdPipelineBarrier2(cb, &di);
		oneshot_submit(d, cb);
	}
	o->u.img = im;
	put(d, s, o);
}

static void op_image_view_create(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_image_view_create);
	const struct umgpu_image_view_create *r = (const void *)h;
	struct obj *io = get(s, r->image, OT_IMG);
	if (!io)
		FAIL(DE_NOENT, r->image);
	struct img *im = io->u.img;
	if (r->view_type > VK_IMAGE_VIEW_TYPE_CUBE_ARRAY || r->base_mip >= im->mips || r->base_layer >= im->layers ||
	    r->mip_count > im->mips - r->base_mip || r->layer_count > im->layers - r->base_layer)
		FAIL(DE_INVAL, r->id);
	for (int i = 0; i < 4; i++)
		if (!enum_ok(r->swizzle[i], VK_COMPONENT_SWIZZLE_A))
			FAIL(DE_INVAL, r->id);
	struct obj *o = newobj(s, r->id, OT_VIEW);
	if (!o)
		FAIL(DE_EXIST, r->id);
	VkImageViewCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->vk,
		.viewType = (VkImageViewType)r->view_type, .format = r->format ? (VkFormat)r->format : im->format,
		.components = { (VkComponentSwizzle)r->swizzle[0], (VkComponentSwizzle)r->swizzle[1],
		                (VkComponentSwizzle)r->swizzle[2], (VkComponentSwizzle)r->swizzle[3] },
		.subresourceRange = { r->aspect ? r->aspect : im->aspect, r->base_mip,
		                      r->mip_count ? r->mip_count : VK_REMAINING_MIP_LEVELS, r->base_layer,
		                      r->layer_count ? r->layer_count : VK_REMAINING_ARRAY_LAYERS } };
	VkResult res = VK->vkCreateImageView(d->dev, &ci, NULL, &o->u.view.vk);
	if (res != VK_SUCCESS) {
		free(o);
		VKFAIL(res, r->id);
	}
	o->u.view.img = im;
	im->refs++;
	put(d, s, o);
}

static void op_sampler_create(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_sampler_create);
	const struct umgpu_sampler_create *r = (const void *)h;
	if (!enum_ok(r->mag_filter, 1) || !enum_ok(r->min_filter, 1) || !enum_ok(r->mipmap_mode, 1) ||
	    !enum_ok(r->address_u, 4) || !enum_ok(r->address_v, 4) || !enum_ok(r->address_w, 4) ||
	    !enum_ok(r->compare_op, 7) || !enum_ok(r->border_color, 5))
		FAIL(DE_INVAL, r->id);
	struct obj *o = newobj(s, r->id, OT_SAMPLER);
	if (!o)
		FAIL(DE_EXIST, r->id);
	float aniso = (float)(r->max_anisotropy ? r->max_anisotropy : 1);
	if (aniso > d->props.limits.maxSamplerAnisotropy)
		aniso = d->props.limits.maxSamplerAnisotropy;
	VkSamplerCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
		.magFilter = (VkFilter)r->mag_filter, .minFilter = (VkFilter)r->min_filter,
		.mipmapMode = (VkSamplerMipmapMode)r->mipmap_mode, .addressModeU = (VkSamplerAddressMode)r->address_u,
		.addressModeV = (VkSamplerAddressMode)r->address_v, .addressModeW = (VkSamplerAddressMode)r->address_w,
		.mipLodBias = r->mip_lod_bias, .anisotropyEnable = aniso > 1.0f, .maxAnisotropy = aniso,
		.compareEnable = !!r->compare_enable, .compareOp = (VkCompareOp)r->compare_op,
		.minLod = r->min_lod, .maxLod = r->max_lod, .borderColor = (VkBorderColor)r->border_color,
		.unnormalizedCoordinates = !!r->unnormalized };
	VkResult res = VK->vkCreateSampler(d->dev, &ci, NULL, &o->u.sampler);
	if (res != VK_SUCCESS) {
		free(o);
		VKFAIL(res, r->id);
	}
	put(d, s, o);
}

static void op_shader_module_create(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_shader_module_create);
	const struct umgpu_shader_module_create *r = (const void *)h;
	if (r->format != UMGPU_SHADER_SPIRV)
		FAIL(DE_NOTSUP, r->id);
	if (r->code_size < 20 || (r->code_size & 3) || r->code_size > (64u << 20))
		FAIL(DE_INVAL, r->id);
	uint32_t *code = NULL;
	const uint32_t *words;
	if (r->src_mem == 0) {
		if (r->code_size > h->size - sizeof(*r))
			FAIL(DE_INVAL, r->id);
		words = (const uint32_t *)(r + 1);
	} else {
		struct obj *mo = get(s, r->src_mem, OT_MEM);
		if (!mo)
			FAIL(DE_NOENT, r->src_mem);
		code = malloc(r->code_size);
		if (!code || guest_copy_in(d, mo->u.mem, r->src_offset, code, r->code_size)) {
			free(code);
			FAIL(DE_INVAL, r->id);
		}
		words = code;
	}
	if (words[0] != 0x07230203u) {
		free(code);
		FAIL(DE_INVAL, r->id);
	}
	struct obj *o = newobj(s, r->id, OT_SHADER);
	if (!o) {
		free(code);
		FAIL(DE_EXIST, r->id);
	}
	VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = r->code_size,
	                                .pCode = words };
	VkResult res = VK->vkCreateShaderModule(d->dev, &ci, NULL, &o->u.shader);
	free(code);
	if (res != VK_SUCCESS) {
		free(o);
		VKFAIL(res, r->id);
	}
	put(d, s, o);
}

static void op_set_layout_create(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_set_layout_create);
	const struct umgpu_set_layout_create *r = (const void *)h;
	if (r->nbindings > 64 || sizeof(*r) + r->nbindings * sizeof(struct umgpu_set_binding) > h->size)
		FAIL(DE_INVAL, r->id);
	if ((r->flags & UMGPU_SETF_PUSH) && !d->has_push_desc)
		FAIL(DE_NOTSUP, r->id);
	VkDescriptorSetLayoutBinding b[64];
	for (uint32_t i = 0; i < r->nbindings; i++) {
		const struct umgpu_set_binding *sb = &r->bindings[i];
		if (sb->type > VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT || sb->count == 0 || sb->count > 4096)
			FAIL(DE_INVAL, r->id);
		b[i] = (VkDescriptorSetLayoutBinding){ sb->binding, (VkDescriptorType)sb->type, sb->count,
		                                       sb->stages & VK_SHADER_STAGE_ALL, NULL };
	}
	struct obj *o = newobj(s, r->id, OT_SETL);
	if (!o)
		FAIL(DE_EXIST, r->id);
	VkDescriptorSetLayoutCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
		.flags = (r->flags & UMGPU_SETF_PUSH) ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0,
		.bindingCount = r->nbindings, .pBindings = b };
	VkResult res = VK->vkCreateDescriptorSetLayout(d->dev, &ci, NULL, &o->u.setl);
	if (res != VK_SUCCESS) {
		free(o);
		VKFAIL(res, r->id);
	}
	put(d, s, o);
}

static void op_pipeline_layout_create(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_pipeline_layout_create);
	const struct umgpu_pipeline_layout_create *r = (const void *)h;
	if (r->nsets > UMGPU_MAX_SETS || r->push_size > d->props.limits.maxPushConstantsSize || (r->push_size & 3))
		FAIL(DE_INVAL, r->id);
	VkDescriptorSetLayout sl[UMGPU_MAX_SETS];
	for (uint32_t i = 0; i < r->nsets; i++) {
		struct obj *so = get(s, r->sets[i], OT_SETL);
		if (!so)
			FAIL(DE_NOENT, r->sets[i]);
		sl[i] = so->u.setl;
	}
	struct obj *o = newobj(s, r->id, OT_PLAYOUT);
	if (!o)
		FAIL(DE_EXIST, r->id);
	VkPushConstantRange pr = { r->push_stages & VK_SHADER_STAGE_ALL, 0, r->push_size };
	VkPipelineLayoutCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = r->nsets,
		.pSetLayouts = sl, .pushConstantRangeCount = r->push_size ? 1 : 0, .pPushConstantRanges = &pr };
	VkResult res = VK->vkCreatePipelineLayout(d->dev, &ci, NULL, &o->u.playout);
	if (res != VK_SUCCESS) {
		free(o);
		VKFAIL(res, r->id);
	}
	put(d, s, o);
}

struct stage_buf {
	char name[256];
	VkSpecializationInfo spec;
	VkSpecializationMapEntry map[64];
};

static int in_rec(const struct umgpu_rec_hdr *h, uint32_t off, uint64_t len)
{
	return off <= h->size && len <= h->size - off;
}

static int stage_info(struct slot *s, const struct umgpu_rec_hdr *h, const struct umgpu_stage *st,
                      VkShaderStageFlagBits bit, VkPipelineShaderStageCreateInfo *out, struct stage_buf *sb)
{
	struct obj *mo = get(s, st->module, OT_SHADER);
	if (!mo)
		return -DE_NOENT;
	if (st->name_len == 0 || st->name_len >= sizeof(sb->name) || !in_rec(h, st->name_off, st->name_len))
		return -DE_INVAL;
	memcpy(sb->name, (const uint8_t *)h + st->name_off, st->name_len);
	sb->name[st->name_len] = 0;
	*out = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		.stage = bit, .module = mo->u.shader, .pName = sb->name };
	if (st->nspec) {
		if (st->nspec > 64 || !in_rec(h, st->spec_off, (uint64_t)st->nspec * sizeof(struct umgpu_spec_entry)) ||
		    !in_rec(h, st->spec_data_off, st->spec_data_size))
			return -DE_INVAL;
		const struct umgpu_spec_entry *e = (const void *)((const uint8_t *)h + st->spec_off);
		for (uint32_t i = 0; i < st->nspec; i++) {
			if (e[i].offset > st->spec_data_size || e[i].size > st->spec_data_size - e[i].offset ||
			    (e[i].size != 1 && e[i].size != 2 && e[i].size != 4 && e[i].size != 8))
				return -DE_INVAL;
			sb->map[i] = (VkSpecializationMapEntry){ e[i].constant_id, e[i].offset, e[i].size };
		}
		sb->spec = (VkSpecializationInfo){ st->nspec, sb->map, st->spec_data_size,
		                                   (const uint8_t *)h + st->spec_data_off };
		out->pSpecializationInfo = &sb->spec;
	}
	return 0;
}

static void op_graphics_pipeline_create(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_graphics_pipeline_create);
	const struct umgpu_graphics_pipeline_create *r = (const void *)h;
	struct obj *lo = get(s, r->layout, OT_PLAYOUT);
	if (!lo)
		FAIL(DE_NOENT, r->layout);
	if (r->ncolor > UMGPU_MAX_COLOR || r->topology > VK_PRIMITIVE_TOPOLOGY_PATCH_LIST || r->polygon_mode > 2 ||
	    !r->samples || r->samples > 64 || (r->samples & (r->samples - 1)) || r->nvtx_bindings > 32 || r->nvtx_attrs > 32 ||
	    !in_rec(h, r->vtx_bindings_off, (uint64_t)r->nvtx_bindings * sizeof(struct umgpu_vtx_binding)) ||
	    !in_rec(h, r->vtx_attrs_off, (uint64_t)r->nvtx_attrs * sizeof(struct umgpu_vtx_attr)))
		FAIL(DE_INVAL, r->id);
	struct stage_buf sb[2];
	VkPipelineShaderStageCreateInfo st[2];
	uint32_t nst = 0;
	int rc = stage_info(s, h, &r->vs, VK_SHADER_STAGE_VERTEX_BIT, &st[nst], &sb[nst]);
	if (rc)
		FAIL(-rc, r->vs.module);
	nst++;
	if (r->fs.module) {
		rc = stage_info(s, h, &r->fs, VK_SHADER_STAGE_FRAGMENT_BIT, &st[nst], &sb[nst]);
		if (rc)
			FAIL(-rc, r->fs.module);
		nst++;
	}
	VkVertexInputBindingDescription vb[32];
	VkVertexInputAttributeDescription va[32];
	const struct umgpu_vtx_binding *rb = (const void *)((const uint8_t *)h + r->vtx_bindings_off);
	const struct umgpu_vtx_attr *ra = (const void *)((const uint8_t *)h + r->vtx_attrs_off);
	for (uint32_t i = 0; i < r->nvtx_bindings; i++) {
		if (rb[i].input_rate > 1 || (rb[i].divisor > 1))
			FAIL(DE_NOTSUP, r->id);
		vb[i] = (VkVertexInputBindingDescription){ rb[i].binding, rb[i].stride, (VkVertexInputRate)rb[i].input_rate };
	}
	for (uint32_t i = 0; i < r->nvtx_attrs; i++)
		va[i] = (VkVertexInputAttributeDescription){ ra[i].location, ra[i].binding, (VkFormat)ra[i].format, ra[i].offset };
	VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
		.vertexBindingDescriptionCount = r->nvtx_bindings, .pVertexBindingDescriptions = vb,
		.vertexAttributeDescriptionCount = r->nvtx_attrs, .pVertexAttributeDescriptions = va };
	VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		.topology = (VkPrimitiveTopology)r->topology };
	VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
		.depthClampEnable = r->depth_clamp ? VK_TRUE : VK_FALSE, .polygonMode = (VkPolygonMode)r->polygon_mode,
		.lineWidth = 1.0f };
	VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
		.rasterizationSamples = (VkSampleCountFlagBits)r->samples, .alphaToCoverageEnable = !!r->alpha_to_coverage,
		.alphaToOneEnable = VK_FALSE };
	VkPipelineDepthStencilStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	VkPipelineColorBlendAttachmentState ba[UMGPU_MAX_COLOR];
	VkFormat cf[UMGPU_MAX_COLOR];
	for (uint32_t i = 0; i < r->ncolor; i++) {
		const struct umgpu_blend *b = &r->blend[i];
		if (b->src_color > VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA || b->dst_color > VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA ||
		    b->src_alpha > VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA || b->dst_alpha > VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA ||
		    b->color_op > VK_BLEND_OP_MAX || b->alpha_op > VK_BLEND_OP_MAX)
			FAIL(DE_INVAL, r->id);
		ba[i] = (VkPipelineColorBlendAttachmentState){ !!b->enable, (VkBlendFactor)b->src_color,
			(VkBlendFactor)b->dst_color, (VkBlendOp)b->color_op, (VkBlendFactor)b->src_alpha,
			(VkBlendFactor)b->dst_alpha, (VkBlendOp)b->alpha_op, b->write_mask & 0xf };
		cf[i] = (VkFormat)r->color_formats[i];
	}
	VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
		.attachmentCount = r->ncolor, .pAttachments = ba };
	static const VkDynamicState dyn[] = {
		VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_DYNAMIC_STATE_CULL_MODE,
		VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
		VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
		VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE,
		VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
		VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
		VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE,
	};
	VkPipelineDynamicStateCreateInfo dy = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
		.dynamicStateCount = sizeof(dyn) / sizeof(dyn[0]), .pDynamicStates = dyn };
	VkPipelineRenderingCreateInfo ri = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
		.colorAttachmentCount = r->ncolor, .pColorAttachmentFormats = cf,
		.depthAttachmentFormat = (VkFormat)r->depth_format, .stencilAttachmentFormat = (VkFormat)r->stencil_format };
	VkGraphicsPipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
		.stageCount = nst, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
		.pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
		.pColorBlendState = &cb, .pDynamicState = &dy, .layout = lo->u.playout };
	struct obj *o = newobj(s, r->id, OT_PIPE);
	if (!o)
		FAIL(DE_EXIST, r->id);
	VkResult res = VK->vkCreateGraphicsPipelines(d->dev, VK_NULL_HANDLE, 1, &ci, NULL, &o->u.pipe.vk);
	if (res != VK_SUCCESS) {
		free(o);
		VKFAIL(res, r->id);
	}
	o->u.pipe.bp = VK_PIPELINE_BIND_POINT_GRAPHICS;
	o->u.pipe.topo = (VkPrimitiveTopology)r->topology;
	o->u.pipe.restart = !!r->primitive_restart;
	o->u.pipe.discard = !!r->raster_discard;
	put(d, s, o);
}

static void op_compute_pipeline_create(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_compute_pipeline_create);
	const struct umgpu_compute_pipeline_create *r = (const void *)h;
	struct obj *lo = get(s, r->layout, OT_PLAYOUT);
	if (!lo)
		FAIL(DE_NOENT, r->layout);
	struct stage_buf sb;
	VkPipelineShaderStageCreateInfo st;
	int rc = stage_info(s, h, &r->cs, VK_SHADER_STAGE_COMPUTE_BIT, &st, &sb);
	if (rc)
		FAIL(-rc, r->cs.module);
	struct obj *o = newobj(s, r->id, OT_PIPE);
	if (!o)
		FAIL(DE_EXIST, r->id);
	VkComputePipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = st,
	                                   .layout = lo->u.playout };
	VkResult res = VK->vkCreateComputePipelines(d->dev, VK_NULL_HANDLE, 1, &ci, NULL, &o->u.pipe.vk);
	if (res != VK_SUCCESS) {
		free(o);
		VKFAIL(res, r->id);
	}
	o->u.pipe.bp = VK_PIPELINE_BIND_POINT_COMPUTE;
	put(d, s, o);
}

static void op_semaphore_create(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_semaphore_create);
	const struct umgpu_semaphore_create *r = (const void *)h;
	if (r->fence_index >= UMGPU_FENCE_COUNT)
		FAIL(DE_INVAL, r->id);
	struct obj *o = newobj(s, r->id, OT_SEM);
	if (!o)
		FAIL(DE_EXIST, r->id);
	VkSemaphoreTypeCreateInfo t = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
	                                .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = r->initial_value };
	VkSemaphoreCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &t };
	VkResult res = VK->vkCreateSemaphore(d->dev, &ci, NULL, &o->u.sem.vk);
	if (res != VK_SUCCESS) {
		free(o);
		VKFAIL(res, r->id);
	}
	o->u.sem.fence_index = r->fence_index;
	__atomic_store_n(&s->st->timeline[r->fence_index], r->initial_value, __ATOMIC_RELEASE);
	put(d, s, o);
}

static void op_command_buffer_create(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_command_buffer_create);
	const struct umgpu_command_buffer_create *r = (const void *)h;
	struct obj *o = newobj(s, r->id, OT_CB);
	if (!o)
		FAIL(DE_EXIST, r->id);
	VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s->pool,
	                                   .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
	VkResult res = VK->vkAllocateCommandBuffers(d->dev, &ai, &o->u.cb.vk);
	if (res != VK_SUCCESS) {
		free(o);
		VKFAIL(res, r->id);
	}
	put(d, s, o);
}

static void op_destroy(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_destroy);
	const struct umgpu_destroy *r = (const void *)h;
	if (r->id == 0 || r->id > UMGPU_USER_ID_MAX)
		FAIL(DE_PERM, r->id);   /* kernel-imported memory is released via the kernel ring */
	struct obj *o = objtab_del(&s->tab, r->id);
	if (!o)
		FAIL(DE_NOENT, r->id);
	if (s->cur_cb == o)
		s->cur_cb = NULL;
	/* with held work the entry queues behind it (a held batch may use o; it was resolved at its SUBMIT, so the id may
	   go at once): it is deferred to the progress of the moment it leaves the FIFO */
	if (o->type == OT_CB) {
		struct deferred *df = calloc(1, sizeof(*df));
		df->kind = DF_FREE_CB;
		df->cb = o->u.cb.vk;
		df->pool = s->pool;
		df->at = d->progress_submitted;
		if (s->held) {
			df->obj = o;     /* a held batch points at it: freed with the entry (run_deferred) */
			held_defer(d, s, df);
		} else {
			defer(d, df);
			free(o);
		}
		return;
	}
	if (o->type != OT_SEM)
		s->destroy_gen++;    /* command buffers recorded before this point may reference o */
	struct deferred *df = calloc(1, sizeof(*df));
	df->kind = DF_DESTROY_OBJ;
	df->obj = o;
	df->at = d->progress_submitted;
	if (s->held)
		held_defer(d, s, df);
	else
		defer(d, df);
}

static void op_resource_export(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_resource_export);
	const struct umgpu_resource_export *r = (const void *)h;
	struct obj *o = get(s, r->id, OT_IMG);
	if (!o)
		FAIL(DE_NOENT, r->id);
	if (o->u.img->mem && o->u.img->mem->kind != MEM_DEVICE)
		FAIL(DE_NOTSUP, r->id);   /* guest-page images stay slot-local so K_MEMORY_RELEASE can revoke them */
	if (d->nexports == d->cap_exports) {
		uint32_t nc = d->cap_exports ? d->cap_exports * 2 : 64;
		struct export_ent *ne = realloc(d->exports, nc * sizeof(*ne));
		if (!ne)
			FAIL(DE_NOMEM, r->id);
		d->exports = ne;
		d->cap_exports = nc;
	}
	uint64_t token = ++d->next_token;
	d->exports[d->nexports++] = (struct export_ent){ token, o->u.img };
	o->u.img->refs++;
	struct umgpu_resp_export e = { { UMGPU_RESP_EXPORT, 0, sizeof(e) }, r->id, r->cookie, token };
	resp_post(s, &e, sizeof(e));
}

static void op_resource_import(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_resource_import);
	const struct umgpu_resource_import *r = (const void *)h;
	struct img *im = NULL;
	for (uint32_t i = 0; i < d->nexports; i++)
		if (d->exports[i].token == r->token)
			im = d->exports[i].img;
	if (!im)
		FAIL(DE_NOENT, r->id);
	struct obj *o = newobj(s, r->id, OT_IMG);
	if (!o)
		FAIL(DE_EXIST, r->id);
	o->u.img = im;
	im->refs++;
	put(d, s, o);
}

/* ------------------------------------------------------------------ execution ops */
static void op_cb_begin(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_cb_begin);
	const struct umgpu_cb_begin *r = (const void *)h;
	struct obj *o = get(s, r->cb, OT_CB);
	if (!o)
		FAIL(DE_NOENT, r->cb);
	if (o->u.cb.recording || s->cur_cb || o->u.cb.busy_until > d->progress_done)
		FAIL(DE_BUSY, r->cb);
	VK->vkResetCommandBuffer(o->u.cb.vk, 0);
	VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	                                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	VkResult res = VK->vkBeginCommandBuffer(o->u.cb.vk, &bi);
	if (res != VK_SUCCESS)
		VKFAIL(res, r->cb);
	set_default_state(d, o->u.cb.vk);
	o->u.cb.recording = 1;
	o->u.cb.executable = 0;
	o->u.cb.gen = s->destroy_gen;
	o->u.cb.begin_seq = ++s->rec_seq;
	s->cur_cb = o;
}

static void op_cb_end(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_cb_end);
	const struct umgpu_cb_end *r = (const void *)h;
	if (!s->cur_cb || s->cur_cb->id != r->cb)
		FAIL(DE_INVAL, r->cb);
	VkResult res = VK->vkEndCommandBuffer(s->cur_cb->u.cb.vk);
	s->cur_cb->u.cb.recording = 0;
	s->cur_cb->u.cb.executable = res == VK_SUCCESS;
	s->cur_cb = NULL;
	if (res != VK_SUCCESS)
		VKFAIL(res, r->cb);
}

static int sem_ops(struct slot *s, const struct umgpu_sem_op *ops, uint32_t n, struct held_sem *out)
{
	for (uint32_t i = 0; i < n; i++) {
		struct obj *o = get(s, ops[i].sem, OT_SEM);
		if (!o)
			return -1;
		out[i] = (struct held_sem){ o, ops[i].value };
	}
	return 0;
}

static void sem_infos(const struct held_sem *hs, uint32_t n, VkSemaphoreSubmitInfo *out)
{
	for (uint32_t i = 0; i < n; i++)
		out[i] = (VkSemaphoreSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = hs[i].o->u.sem.vk,
		                                  .value = hs[i].v, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
}

/* to the queue now; 0 or the submit_batch error. sig_max only moves once vkQueueSubmit2 accepted the batch. */
static int issue_submit(struct umgpu_dev *d, struct slot *s, struct obj *const *cbo, uint32_t ncb,
                        const struct held_sem *w, uint32_t nw, const struct held_sem *sg, uint32_t ns)
{
	VkCommandBuffer cbs[64];
	VkSemaphoreSubmitInfo wi[64], si[64];
	for (uint32_t i = 0; i < ncb; i++)
		cbs[i] = cbo[i]->u.cb.vk;
	sem_infos(w, nw, wi);
	sem_infos(sg, ns, si);
	uint64_t v;
	int rc = submit_batch(d, s, cbs, ncb, nw ? wi : NULL, nw, ns ? si : NULL, ns, &v);
	if (rc)
		return rc;
	for (uint32_t i = 0; i < ns; i++)
		if (sg[i].v > sg[i].o->u.sem.sig_max)
			sg[i].o->u.sem.sig_max = sg[i].v;
	for (uint32_t i = 0; i < ncb; i++) {
		cbo[i]->u.cb.busy_until = v;
		cbo[i]->u.cb.executable = 0;
	}
	return 0;
}

static struct held *held_new(int kind, uint32_t ncb, uint32_t nw, uint32_t ns)
{
	uint64_t bytes = sizeof(struct held) + ncb * sizeof(struct obj *) + (uint64_t)(nw + ns) * sizeof(struct held_sem);
	struct held *e = calloc(1, bytes);
	if (!e)
		return NULL;
	e->kind = kind;
	e->ncb = ncb; e->nwait = nw; e->nsig = ns;
	e->cbo = (struct obj **)(e + 1);
	e->w = (struct held_sem *)(e->cbo + ncb);
	e->sg = e->w + nw;
	e->bytes = bytes;
	return e;
}

static void op_submit(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_submit);
	const struct umgpu_submit *r = (const void *)h;
	if (r->queue != 0 || r->ncb > 64 || r->nwait > 64 || r->nsignal > 64)
		FAIL(DE_INVAL, 0);
	uint32_t cb_bytes = umgpu_align8(r->ncb * 4);
	if (sizeof(*r) + cb_bytes + (uint64_t)(r->nwait + r->nsignal) * sizeof(struct umgpu_sem_op) > h->size)
		FAIL(DE_INVAL, 0);
	const uint32_t *ids = (const uint32_t *)(r + 1);
	const struct umgpu_sem_op *w = (const void *)((const uint8_t *)(r + 1) + cb_bytes);
	const struct umgpu_sem_op *sg = w + r->nwait;
	struct obj *cbo[64];
	for (uint32_t i = 0; i < r->ncb; i++) {
		cbo[i] = get(s, ids[i], OT_CB);
		if (!cbo[i] || !cbo[i]->u.cb.executable)
			FAIL(DE_INVAL, ids[i]);   /* not recorded, still recording, or already submitted (one-time) */
		if (cbo[i]->u.cb.gen != s->destroy_gen)
			FAIL(DE_STALE, ids[i]);   /* a resource was destroyed after recording began */
		for (uint32_t j = 0; j < i; j++)
			if (cbo[j] == cbo[i])
				FAIL(DE_INVAL, ids[i]);
	}
	struct held_sem hw[64], hs[64];
	if (sem_ops(s, w, r->nwait, hw) || sem_ops(s, sg, r->nsignal, hs))
		FAIL(DE_NOENT, 0);
	if (!s->held && held_covered(d, hw, r->nwait)) {
		int rc = issue_submit(d, s, cbo, r->ncb, hw, r->nwait, hs, r->nsignal);
		if (rc)
			VKFAIL(rc, 0);
		return;
	}
	/* held: resolved now; its command buffers are no longer executable and stay busy (CB_BEGIN refuses them) */
	struct held *e = held_new(HE_SUBMIT, r->ncb, r->nwait, r->nsignal);
	if (!e)
		FAIL(DE_NOMEM, 0);
	memcpy(e->cbo, cbo, r->ncb * sizeof(*cbo));
	memcpy(e->w, hw, r->nwait * sizeof(*hw));
	memcpy(e->sg, hs, r->nsignal * sizeof(*hs));
	if (held_push(d, s, e)) {
		free(e);
		return;   /* the FIFO is full: the slot failed (its error posted) */
	}
	for (uint32_t i = 0; i < r->ncb; i++) {
		cbo[i]->u.cb.busy_until = UMGPU_CB_HELD;
		cbo[i]->u.cb.executable = 0;
	}
}

/* d->lock held: true if a signal of e is not above what the semaphore already has or a queued batch gives it (an
   invalid Vulkan signal: refused, not passed on) */
static int signals_stale(struct umgpu_dev *d, const struct held_sem *sg, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		uint64_t c = 0;
		d->vk.vkGetSemaphoreCounterValue(d->dev, sg[i].o->u.sem.vk, &c);
		uint64_t top = c > sg[i].o->u.sem.sig_max ? c : sg[i].o->u.sem.sig_max;
		if (sg[i].v <= top)
			return 1;
	}
	return 0;
}

void release_submit(struct umgpu_dev *d, struct slot *s, struct held *e)
{
	int stale = signals_stale(d, e->sg, e->nsig);
	int rc = stale ? 0 : issue_submit(d, s, e->cbo, e->ncb, e->w, e->nwait, e->sg, e->nsig);
	if (stale || rc) {
		for (uint32_t i = 0; i < e->ncb; i++)
			e->cbo[i]->u.cb.busy_until = d->progress_submitted;   /* never ran: may be re-recorded */
		slot_error(d, s, stale ? DE_INVAL : DE_IO, rc, UMGPU_OP_SUBMIT, 0);
	}
}

static int disp_format(VkFormat f, uint32_t *out)
{
	switch (f) {
	case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: *out = 1; return 0;  /* UMDISP_FMT_XRGB8888 */
	case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: *out = 3; return 0;  /* UMDISP_FMT_XBGR8888 */
	case VK_FORMAT_A2R10G10B10_UNORM_PACK32: *out = 4; return 0;                      /* UMDISP_FMT_XRGB2101010 */
	default: return -1;
	}
}

/* staging buffer + copy of the image, to the queue now; errors go to the slot (op PRESENT) */
static void issue_present(struct umgpu_dev *d, struct slot *s, struct obj *io, const struct held_sem *hw, uint32_t nw,
                          struct obj *so, uint64_t signal_value, uint32_t display, uint32_t plane)
{
	const uint32_t op = UMGPU_OP_PRESENT;
	struct img *im = io->u.img;
	uint32_t fmt = 0;
	(void)disp_format(im->format, &fmt);   /* checked when the record was read */
	VkSemaphoreSubmitInfo wi;
	if (nw)
		sem_infos(hw, 1, &wi);
	struct deferred *df = calloc(1, sizeof(*df));
	if (!df) {
		slot_error(d, s, DE_NOMEM, 0, op, io->id);
		return;
	}
	uint64_t bytes = (uint64_t)im->w * im->h * 4;
	df->staging = bytes;
	d->staging_bytes += bytes;
	VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
	                          .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
	VkResult res = VK->vkCreateBuffer(d->dev, &bi, NULL, &df->buf);
	VkMemoryRequirements req;
	int ti = -1;
	if (res == VK_SUCCESS) {
		VK->vkGetBufferMemoryRequirements(d->dev, df->buf, &req);
		ti = umgpu_find_memtype(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
		VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
		                            .memoryTypeIndex = (uint32_t)ti };
		res = ti < 0 ? VK_ERROR_OUT_OF_HOST_MEMORY : VK->vkAllocateMemory(d->dev, &ai, NULL, &df->bmem);
	}
	if (res == VK_SUCCESS)
		res = VK->vkBindBufferMemory(d->dev, df->buf, df->bmem, 0);
	if (res == VK_SUCCESS)
		res = VK->vkMapMemory(d->dev, df->bmem, 0, VK_WHOLE_SIZE, 0, &df->map);
	VkCommandBuffer cb = res == VK_SUCCESS ? oneshot_begin(d) : VK_NULL_HANDLE;
	if (!cb) {
		df->kind = DF_FREE_STAGING;
		df->at = d->progress_submitted;
		defer(d, df);
		slot_error(d, s, DE_IO, (int)res, op, io->id);
		return;
	}
	global_barrier(d, cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
	               VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
	VkBufferImageCopy rg = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
	                         .imageExtent = { im->w, im->h, 1 } };
	VK->vkCmdCopyImageToBuffer(cb, im->vk, VK_IMAGE_LAYOUT_GENERAL, df->buf, 1, &rg);
	global_barrier(d, cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
	               VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
	VK->vkEndCommandBuffer(cb);
	uint64_t v;
	int rc = submit_batch(d, NULL, &cb, 1, &wi, nw, NULL, 0, &v);
	df->kind = rc ? DF_FREE_STAGING : DF_PRESENT;
	df->cb = cb;
	df->pool = d->internal_pool;
	df->at = rc ? d->progress_submitted : v;
	df->w = im->w; df->h = im->h; df->stride = im->w * 4; df->fmt = fmt;
	df->display = display; df->plane = plane;
	df->slot = s->idx;   /* slot_close clears signal_sem: the slot's semaphores go with it */
	if (so) {
		df->signal_sem = so->u.sem.vk;
		df->signal_value = signal_value;
	}
	defer(d, df);
	if (rc)
		slot_error(d, s, DE_IO, rc, op, io->id);
}

static void op_present(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_present);
	const struct umgpu_present *r = (const void *)h;
	if (!d->cfg.present)
		FAIL(DE_NOTSUP, r->image);
	struct obj *io = get(s, r->image, OT_IMG);
	if (!io)
		FAIL(DE_NOENT, r->image);
	struct img *im = io->u.img;
	uint32_t fmt;
	if (disp_format(im->format, &fmt) || im->type != VK_IMAGE_TYPE_2D || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT)
		FAIL(DE_NOTSUP, r->image);
	struct held_sem hw[1];
	uint32_t nw = 0;
	if (r->wait.sem) {
		if (sem_ops(s, &r->wait, 1, hw))
			FAIL(DE_NOENT, r->wait.sem);
		nw = 1;
	}
	struct obj *so = NULL;
	if (r->signal.sem && !(so = get(s, r->signal.sem, OT_SEM)))
		FAIL(DE_NOENT, r->signal.sem);
	if (!s->held && held_covered(d, hw, nw)) {
		issue_present(d, s, io, hw, nw, so, r->signal.value, r->display, r->plane);
		return;
	}
	/* held: only the resolved objects (an image DESTROYed meanwhile stays until this leaves the FIFO); the staging
	   buffer is built at release, under the in-flight budget (held_drain) */
	struct held *e = held_new(HE_PRESENT, 0, nw, so ? 1 : 0);
	if (!e)
		FAIL(DE_NOMEM, r->image);
	if (nw)
		e->w[0] = hw[0];
	if (so)
		e->sg[0] = (struct held_sem){ so, r->signal.value };
	e->img = io;
	e->display = r->display;
	e->plane = r->plane;
	if (held_push(d, s, e))
		free(e);   /* the FIFO is full: the slot failed (its error posted) */
}

uint64_t present_staging_bytes(const struct held *e)
{
	return (uint64_t)e->img->u.img->w * e->img->u.img->h * 4;
}

void release_present(struct umgpu_dev *d, struct slot *s, struct held *e)
{
	issue_present(d, s, e->img, e->w, e->nwait, e->nsig ? e->sg[0].o : NULL, e->nsig ? e->sg[0].v : 0, e->display,
	              e->plane);
}

static void op_exec_stream(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h, int in_stream)
{
	NEED(struct umgpu_exec_stream);
	const struct umgpu_exec_stream *r = (const void *)h;
	if (in_stream)
		FAIL(DE_INVAL, r->mem);
	struct obj *mo = get(s, r->mem, OT_MEM);
	if (!mo)
		FAIL(DE_NOENT, r->mem);
	if (r->size > (16u << 20) || (r->size & 7))
		FAIL(DE_INVAL, r->mem);
	uint8_t *buf = malloc(r->size ? r->size : 8);
	if (!buf || guest_copy_in(d, mo->u.mem, r->offset, buf, r->size)) {
		free(buf);
		FAIL(DE_INVAL, r->mem);
	}
	uint64_t save = s->pos;
	for (uint64_t off = 0; off < r->size;) {
		struct umgpu_rec_hdr *rh = (struct umgpu_rec_hdr *)(buf + off);
		if (r->size - off < 8 || rh->size < 8 || (rh->size & 7) || rh->size > r->size - off ||
		    rh->op == UMGPU_OP_PAD || rh->op == UMGPU_OP_EXEC_STREAM) {
			slot_error(d, s, DE_INVAL, 0, UMGPU_OP_EXEC_STREAM, r->mem);
			break;
		}
		exec_record(d, s, rh, 1);
		if (s->failed)
			break;   /* slot_fail (full FIFO) inside the stream: the rest is dropped like the ring's */
		off += rh->size;
	}
	s->pos = save;
	free(buf);
}

/* d->lock held, only while the slot has held work (process_slot): does this EXEC_STREAM record's stream contain a
   MEMORY_INVALIDATE that must wait for that work (held_inval_waits)? Anything malformed answers no (op_exec_stream
   reports it). */
int stream_has_invalidate(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	if (h->size < sizeof(struct umgpu_exec_stream))
		return 0;
	const struct umgpu_exec_stream *r = (const void *)h;
	struct obj *mo = get(s, r->mem, OT_MEM);
	if (!mo || r->size > (16u << 20) || (r->size & 7) || !r->size)
		return 0;
	uint8_t *buf = malloc(r->size);
	int found = 0;
	if (buf && !guest_copy_in(d, mo->u.mem, r->offset, buf, r->size)) {
		for (uint64_t off = 0; off + 8 <= r->size;) {
			const struct umgpu_rec_hdr *rh = (const struct umgpu_rec_hdr *)(buf + off);
			if (rh->size < 8 || (rh->size & 7) || rh->size > r->size - off)
				break;
			if (rh->op == UMGPU_OP_MEMORY_INVALIDATE && rh->size >= sizeof(struct umgpu_memory_range) &&
			    held_inval_waits(s, ((const struct umgpu_memory_range *)rh)->mem)) {
				found = 1;
				break;
			}
			off += rh->size;
		}
	}
	free(buf);
	return found;
}

static void op_semaphore_signal(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_semaphore_signal);
	const struct umgpu_semaphore_signal *r = (const void *)h;
	struct obj *o = get(s, r->sem, OT_SEM);
	if (!o)
		FAIL(DE_NOENT, r->sem);
	VkSemaphoreSignalInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = o->u.sem.vk,
	                             .value = r->value };
	VkResult res = VK->vkSignalSemaphore(d->dev, &si);
	if (res != VK_SUCCESS)
		VKFAIL(res, r->sem);
	if (s->held)
		held_drain(d, s);   /* the wait it was held for may be met now */
	mirror_fences(d);
	if (d->env.raise_irq)
		d->env.raise_irq(d->env.ctx);
}

static void op_memory_range(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_memory_range);
	const struct umgpu_memory_range *r = (const void *)h;
	struct obj *o = get(s, r->mem, OT_MEM);
	if (!o)
		FAIL(DE_NOENT, r->mem);
	struct mem *m = o->u.mem;
	if (r->offset > m->size || r->size > m->size - r->offset)
		FAIL(DE_INVAL, r->mem);
	if (m->kind != MEM_GUEST_SHADOW)
		return;  /* imported pages are the GPU's memory: nothing to do (device memory: nothing possible) */
	if (h->op == UMGPU_OP_MEMORY_FLUSH) {
		guest_copy_in(d, m, r->offset, m->shadow + r->offset, r->size);
	} else {
		/* after all previously submitted work, held work included, if it may use m: process_slot does not read such
		   an invalidate while the slot holds that work (held_inval_waits), so here it can only come from earlier in
		   the same stream. That cannot wait, and running early would miss it: refused (DE_BUSY), no copy-out. Our
		   own encoders send no EXEC_STREAM. Held work that does not use m is not waited for (it may never run). */
		if (s->held && held_uses_mem(s, m))
			FAIL(DE_BUSY, r->mem);
		/* A failed wait (or a lost device) may leave the shadow half written: no copy-out, the client gets the error
		   (and the device is marked lost, as for a failed close; a timeout only answers the error).
		   The wait runs without d->lock, as in close and release: the completer needs the lock to signal a present's
		   semaphore, and work that waits on that semaphore would otherwise never finish. o and m stay valid: only
		   this worker thread removes table entries. */
		uint64_t want = d->progress_submitted;
		pthread_mutex_unlock(&d->lock);
		VkResult wr = wait_progress_limited(d, want);
		pthread_mutex_lock(&d->lock);
		if (wr == VK_TIMEOUT) {
			atomic_fetch_add(&d->wait_timeouts, 1);
			VKFAIL(VK_TIMEOUT, r->mem);
		}
		if (wr != VK_SUCCESS || d->lost) {
			if (wr != VK_SUCCESS)
				mark_lost(d);
			VKFAIL(wr != VK_SUCCESS ? wr : VK_ERROR_DEVICE_LOST, r->mem);
		}
		guest_copy_out(d, m, r->offset, m->shadow + r->offset, r->size);
	}
}

static void op_query_format(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	NEED(struct umgpu_query_format);
	const struct umgpu_query_format *r = (const void *)h;
	VkFormatProperties fp = { 0 };
	if (r->format && r->format < 1000000000u)
		d->vk.vkGetPhysicalDeviceFormatProperties(d->pdev, (VkFormat)r->format, &fp);
	VkFormatFeatureFlags f = fp.optimalTilingFeatures;
	uint32_t out = 0;
	if (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) out |= UMGPU_FMT_SAMPLED;
	if (f & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) out |= UMGPU_FMT_STORAGE;
	if (f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) out |= UMGPU_FMT_COLOR;
	if (f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) out |= UMGPU_FMT_BLEND;
	if (f & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) out |= UMGPU_FMT_DEPTH;
	if (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) out |= UMGPU_FMT_FILTER;
	if (out & (UMGPU_FMT_COLOR | UMGPU_FMT_DEPTH)) out |= UMGPU_FMT_MSAA;
	struct umgpu_resp_format rf = { { UMGPU_RESP_FORMAT, 0, sizeof(rf) }, r->format, r->cookie, out, 0 };
	resp_post(s, &rf, sizeof(rf));
}

/* ------------------------------------------------------------------ recorded commands */
static VkImageView view_of(struct slot *s, uint32_t id, int *bad)
{
	if (!id)
		return VK_NULL_HANDLE;
	struct obj *o = get(s, id, OT_VIEW);
	if (!o) {
		*bad = 1;
		return VK_NULL_HANDLE;
	}
	return o->u.view.vk;
}

static int att(struct slot *s, const struct umgpu_attachment *a, VkRenderingAttachmentInfo *o)
{
	int bad = 0;
	*o = (VkRenderingAttachmentInfo){ .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
		.imageView = view_of(s, a->view, &bad), .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
		.resolveMode = a->resolve_view ? (VkResolveModeFlagBits)a->resolve_mode : VK_RESOLVE_MODE_NONE,
		.resolveImageView = view_of(s, a->resolve_view, &bad), .resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL,
		.loadOp = (VkAttachmentLoadOp)a->load_op, .storeOp = (VkAttachmentStoreOp)a->store_op };
	memcpy(&o->clearValue, &a->clear, sizeof(a->clear));
	if (a->load_op > VK_ATTACHMENT_LOAD_OP_DONT_CARE || a->store_op > VK_ATTACHMENT_STORE_OP_DONT_CARE ||
	    a->resolve_mode > VK_RESOLVE_MODE_MAX_BIT)
		bad = 1;
	return bad ? -1 : 0;
}

static struct obj *buf_of(struct slot *s, uint32_t id) { return get(s, id, OT_BUF); }

static VkImageSubresourceLayers sub_layers(const struct img *im, const struct umgpu_image_sub *sb)
{
	return (VkImageSubresourceLayers){ sb->aspect ? sb->aspect : im->aspect, sb->mip, sb->base_layer,
	                                   sb->layer_count ? sb->layer_count : 1 };
}

static int sub_ok(const struct img *im, const struct umgpu_image_sub *sb)
{
	uint32_t lc = sb->layer_count ? sb->layer_count : 1;
	return sb->mip < im->mips && sb->base_layer < im->layers && lc <= im->layers - sb->base_layer;
}

static void exec_cmd(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h)
{
	if (!s->cur_cb)
		FAIL(DE_INVAL, 0);
	VkCommandBuffer cb = s->cur_cb->u.cb.vk;
	switch (h->op) {
	case UMGPU_OP_CMD_BEGIN_RENDERING: {
		NEED(struct umgpu_cmd_begin_rendering);
		const struct umgpu_cmd_begin_rendering *r = (const void *)h;
		if (r->ncolor > UMGPU_MAX_COLOR || !r->width || !r->height)
			FAIL(DE_INVAL, 0);
		VkRenderingAttachmentInfo c[UMGPU_MAX_COLOR], dpt, stc;
		for (uint32_t i = 0; i < r->ncolor; i++)
			if (att(s, &r->color[i], &c[i]))
				FAIL(DE_INVAL, r->color[i].view);
		if (att(s, &r->depth, &dpt) || att(s, &r->stencil, &stc))
			FAIL(DE_INVAL, r->depth.view);
		VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
			.renderArea = { { r->x, r->y }, { r->width, r->height } }, .layerCount = r->layers ? r->layers : 1,
			.colorAttachmentCount = r->ncolor, .pColorAttachments = c,
			.pDepthAttachment = r->depth.view ? &dpt : NULL, .pStencilAttachment = r->stencil.view ? &stc : NULL };
		VK->vkCmdBeginRendering(cb, &ri);
		VkViewport vp = { (float)r->x, (float)r->y, (float)r->width, (float)r->height, 0.0f, 1.0f };
		VkRect2D sc = { { r->x, r->y }, { r->width, r->height } };
		VK->vkCmdSetViewportWithCount(cb, 1, &vp);
		VK->vkCmdSetScissorWithCount(cb, 1, &sc);
		break;
	}
	case UMGPU_OP_CMD_END_RENDERING:
		VK->vkCmdEndRendering(cb);
		break;
	case UMGPU_OP_CMD_BIND_PIPELINE: {
		NEED(struct umgpu_cmd_bind_pipeline);
		const struct umgpu_cmd_bind_pipeline *r = (const void *)h;
		struct obj *p = get(s, r->pipeline, OT_PIPE);
		if (!p || (uint32_t)p->u.pipe.bp != r->bind_point)
			FAIL(DE_NOENT, r->pipeline);
		VK->vkCmdBindPipeline(cb, p->u.pipe.bp, p->u.pipe.vk);
		if (p->u.pipe.bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
			VK->vkCmdSetPrimitiveTopology(cb, p->u.pipe.topo);
			VK->vkCmdSetPrimitiveRestartEnable(cb, p->u.pipe.restart);
			VK->vkCmdSetRasterizerDiscardEnable(cb, p->u.pipe.discard);
		}
		break;
	}
	case UMGPU_OP_CMD_SET_VIEWPORT: {
		NEED(struct umgpu_cmd_set_viewport);
		const struct umgpu_cmd_set_viewport *r = (const void *)h;
		if (r->first != 0 || !r->count || r->count > 16 || sizeof(*r) + r->count * sizeof(r->vp[0]) > h->size)
			FAIL(DE_INVAL, 0);
		VkViewport v[16];
		for (uint32_t i = 0; i < r->count; i++)
			v[i] = (VkViewport){ r->vp[i].x, r->vp[i].y, r->vp[i].w, r->vp[i].h, r->vp[i].min_depth, r->vp[i].max_depth };
		VK->vkCmdSetViewportWithCount(cb, r->count, v);
		break;
	}
	case UMGPU_OP_CMD_SET_SCISSOR: {
		NEED(struct umgpu_cmd_set_scissor);
		const struct umgpu_cmd_set_scissor *r = (const void *)h;
		if (r->first != 0 || !r->count || r->count > 16 || sizeof(*r) + r->count * sizeof(r->r[0]) > h->size)
			FAIL(DE_INVAL, 0);
		VkRect2D v[16];
		for (uint32_t i = 0; i < r->count; i++)
			v[i] = (VkRect2D){ { r->r[i].x < 0 ? 0 : r->r[i].x, r->r[i].y < 0 ? 0 : r->r[i].y }, { r->r[i].w, r->r[i].h } };
		VK->vkCmdSetScissorWithCount(cb, r->count, v);
		break;
	}
	case UMGPU_OP_CMD_SET_RASTER: {
		NEED(struct umgpu_cmd_set_raster);
		const struct umgpu_cmd_set_raster *r = (const void *)h;
		if (r->cull_mode > 3 || r->front_face > 1 || r->topology > VK_PRIMITIVE_TOPOLOGY_PATCH_LIST)
			FAIL(DE_INVAL, 0);
		VK->vkCmdSetCullMode(cb, r->cull_mode);
		VK->vkCmdSetFrontFace(cb, (VkFrontFace)r->front_face);
		VK->vkCmdSetPrimitiveTopology(cb, (VkPrimitiveTopology)r->topology);
		VK->vkCmdSetDepthBiasEnable(cb, !!r->depth_bias_enable);
		VK->vkCmdSetDepthBias(cb, r->depth_bias_constant, r->depth_bias_clamp, r->depth_bias_slope);
		break;
	}
	case UMGPU_OP_CMD_SET_DEPTH_STENCIL: {
		NEED(struct umgpu_cmd_set_depth_stencil);
		const struct umgpu_cmd_set_depth_stencil *r = (const void *)h;
		const struct umgpu_stencil_face *f[2] = { &r->front, &r->back };
		if (r->depth_compare > 7)
			FAIL(DE_INVAL, 0);
		for (int i = 0; i < 2; i++)
			if (f[i]->fail_op > 7 || f[i]->pass_op > 7 || f[i]->depth_fail_op > 7 || f[i]->compare_op > 7)
				FAIL(DE_INVAL, 0);
		VK->vkCmdSetDepthTestEnable(cb, !!r->depth_test);
		VK->vkCmdSetDepthWriteEnable(cb, !!r->depth_write);
		VK->vkCmdSetDepthCompareOp(cb, (VkCompareOp)r->depth_compare);
		VK->vkCmdSetStencilTestEnable(cb, !!r->stencil_test);
		for (int i = 0; i < 2; i++) {
			VkStencilFaceFlags fl = i ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
			VK->vkCmdSetStencilOp(cb, fl, (VkStencilOp)f[i]->fail_op, (VkStencilOp)f[i]->pass_op,
			                      (VkStencilOp)f[i]->depth_fail_op, (VkCompareOp)f[i]->compare_op);
			VK->vkCmdSetStencilCompareMask(cb, fl, f[i]->compare_mask);
			VK->vkCmdSetStencilWriteMask(cb, fl, f[i]->write_mask);
			VK->vkCmdSetStencilReference(cb, fl, f[i]->reference);
		}
		break;
	}
	case UMGPU_OP_CMD_SET_BLEND_CONSTANTS: {
		NEED(struct umgpu_cmd_set_blend_constants);
		VK->vkCmdSetBlendConstants(cb, ((const struct umgpu_cmd_set_blend_constants *)h)->c);
		break;
	}
	case UMGPU_OP_CMD_BIND_VERTEX_BUFFERS: {
		NEED(struct umgpu_cmd_bind_vertex_buffers);
		const struct umgpu_cmd_bind_vertex_buffers *r = (const void *)h;
		if (!r->count || r->count > 32 || r->first > 31 || r->first + r->count > 32 ||
		    sizeof(*r) + r->count * sizeof(r->b[0]) > h->size)
			FAIL(DE_INVAL, 0);
		VkBuffer b[32];
		VkDeviceSize o[32];
		for (uint32_t i = 0; i < r->count; i++) {
			struct obj *bo = buf_of(s, r->b[i].buffer);
			if (!bo || r->b[i].offset >= bo->u.buf.size)
				FAIL(DE_NOENT, r->b[i].buffer);
			b[i] = bo->u.buf.vk;
			o[i] = r->b[i].offset;
		}
		VK->vkCmdBindVertexBuffers(cb, r->first, r->count, b, o);
		break;
	}
	case UMGPU_OP_CMD_BIND_INDEX_BUFFER: {
		NEED(struct umgpu_cmd_bind_index_buffer);
		const struct umgpu_cmd_bind_index_buffer *r = (const void *)h;
		struct obj *bo = buf_of(s, r->buffer);
		if (!bo || r->offset >= bo->u.buf.size || r->index_type > 1)
			FAIL(DE_INVAL, r->buffer);
		VK->vkCmdBindIndexBuffer(cb, bo->u.buf.vk, r->offset, (VkIndexType)r->index_type);
		break;
	}
	case UMGPU_OP_CMD_PUSH_CONSTANTS: {
		NEED(struct umgpu_cmd_push_constants);
		const struct umgpu_cmd_push_constants *r = (const void *)h;
		struct obj *lo = get(s, r->layout, OT_PLAYOUT);
		if (!lo || !r->size || (r->size & 3) || (r->offset & 3) || r->offset > d->props.limits.maxPushConstantsSize ||
		    r->size > d->props.limits.maxPushConstantsSize - r->offset || r->size > h->size - sizeof(*r))
			FAIL(DE_INVAL, r->layout);
		VK->vkCmdPushConstants(cb, lo->u.playout, r->stages & VK_SHADER_STAGE_ALL, r->offset, r->size, r + 1);
		break;
	}
	case UMGPU_OP_CMD_PUSH_DESCRIPTORS: {
		NEED(struct umgpu_cmd_push_descriptors);
		const struct umgpu_cmd_push_descriptors *r = (const void *)h;
		struct obj *lo = get(s, r->layout, OT_PLAYOUT);
		if (!d->has_push_desc)
			FAIL(DE_NOTSUP, 0);
		if (!lo || r->bind_point > 1 || r->set >= UMGPU_MAX_SETS || !r->nwrites || r->nwrites > 64 ||
		    sizeof(*r) + r->nwrites * sizeof(r->w[0]) > h->size)
			FAIL(DE_INVAL, r->layout);
		VkWriteDescriptorSet w[64];
		VkDescriptorBufferInfo bi[64];
		VkDescriptorImageInfo ii[64];
		for (uint32_t i = 0; i < r->nwrites; i++) {
			const struct umgpu_desc_write *x = &r->w[i];
			w[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = x->binding,
				.dstArrayElement = x->array_element, .descriptorCount = 1, .descriptorType = (VkDescriptorType)x->type };
			switch (x->type) {
			case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
				struct obj *bo = buf_of(s, x->object);
				if (!bo || x->offset >= bo->u.buf.size)
					FAIL(DE_NOENT, x->object);
				bi[i] = (VkDescriptorBufferInfo){ bo->u.buf.vk, x->offset, x->range ? x->range : VK_WHOLE_SIZE };
				w[i].pBufferInfo = &bi[i];
				break;
			}
			case VK_DESCRIPTOR_TYPE_SAMPLER: {
				struct obj *so = get(s, x->object, OT_SAMPLER);
				if (!so)
					FAIL(DE_NOENT, x->object);
				ii[i] = (VkDescriptorImageInfo){ so->u.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
				w[i].pImageInfo = &ii[i];
				break;
			}
			case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
			case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
				struct obj *vo = get(s, x->object, OT_VIEW);
				struct obj *so = x->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ? get(s, x->sampler, OT_SAMPLER) : NULL;
				if (!vo || (x->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && !so))
					FAIL(DE_NOENT, x->object);
				ii[i] = (VkDescriptorImageInfo){ so ? so->u.sampler : VK_NULL_HANDLE, vo->u.view.vk, VK_IMAGE_LAYOUT_GENERAL };
				w[i].pImageInfo = &ii[i];
				break;
			}
			default:
				FAIL(DE_NOTSUP, x->object);   /* texel buffers / input attachments: planned */
			}
		}
		VK->vkCmdPushDescriptorSetKHR(cb, (VkPipelineBindPoint)r->bind_point, lo->u.playout, r->set, r->nwrites, w);
		break;
	}
	case UMGPU_OP_CMD_DRAW: {
		NEED(struct umgpu_cmd_draw);
		const struct umgpu_cmd_draw *r = (const void *)h;
		VK->vkCmdDraw(cb, r->vertex_count, r->instance_count, r->first_vertex, r->first_instance);
		break;
	}
	case UMGPU_OP_CMD_DRAW_INDEXED: {
		NEED(struct umgpu_cmd_draw_indexed);
		const struct umgpu_cmd_draw_indexed *r = (const void *)h;
		VK->vkCmdDrawIndexed(cb, r->index_count, r->instance_count, r->first_index, r->vertex_offset, r->first_instance);
		break;
	}
	case UMGPU_OP_CMD_DRAW_INDIRECT:
	case UMGPU_OP_CMD_DRAW_INDEXED_INDIRECT: {
		NEED(struct umgpu_cmd_draw_indirect);
		const struct umgpu_cmd_draw_indirect *r = (const void *)h;
		struct obj *bo = buf_of(s, r->buffer);
		if (!bo || r->offset >= bo->u.buf.size || (r->offset & 3) || r->draw_count > 65536)
			FAIL(DE_INVAL, r->buffer);
		if (h->op == UMGPU_OP_CMD_DRAW_INDIRECT)
			VK->vkCmdDrawIndirect(cb, bo->u.buf.vk, r->offset, r->draw_count, r->stride);
		else
			VK->vkCmdDrawIndexedIndirect(cb, bo->u.buf.vk, r->offset, r->draw_count, r->stride);
		break;
	}
	case UMGPU_OP_CMD_DISPATCH: {
		NEED(struct umgpu_cmd_dispatch);
		const struct umgpu_cmd_dispatch *r = (const void *)h;
		const uint32_t *mx = d->props.limits.maxComputeWorkGroupCount;
		if (r->x > mx[0] || r->y > mx[1] || r->z > mx[2])
			FAIL(DE_INVAL, 0);
		VK->vkCmdDispatch(cb, r->x, r->y, r->z);
		break;
	}
	case UMGPU_OP_CMD_DISPATCH_INDIRECT: {
		NEED(struct umgpu_cmd_dispatch_indirect);
		const struct umgpu_cmd_dispatch_indirect *r = (const void *)h;
		struct obj *bo = buf_of(s, r->buffer);
		if (!bo || (r->offset & 3) || r->offset + 12 > bo->u.buf.size)
			FAIL(DE_INVAL, r->buffer);
		VK->vkCmdDispatchIndirect(cb, bo->u.buf.vk, r->offset);
		break;
	}
	case UMGPU_OP_CMD_COPY_BUFFER: {
		NEED(struct umgpu_cmd_copy_buffer);
		const struct umgpu_cmd_copy_buffer *r = (const void *)h;
		struct obj *a = buf_of(s, r->src), *b = buf_of(s, r->dst);
		if (!a || !b || !r->nregions || r->nregions > 256 || sizeof(*r) + r->nregions * sizeof(r->r[0]) > h->size)
			FAIL(DE_INVAL, r->src);
		VkBufferCopy c[256];
		for (uint32_t i = 0; i < r->nregions; i++) {
			const struct umgpu_buffer_copy *x = &r->r[i];
			if (!x->size || x->src_offset > a->u.buf.size || x->size > a->u.buf.size - x->src_offset ||
			    x->dst_offset > b->u.buf.size || x->size > b->u.buf.size - x->dst_offset)
				FAIL(DE_INVAL, r->src);
			c[i] = (VkBufferCopy){ x->src_offset, x->dst_offset, x->size };
		}
		VK->vkCmdCopyBuffer(cb, a->u.buf.vk, b->u.buf.vk, r->nregions, c);
		break;
	}
	case UMGPU_OP_CMD_COPY_BUFFER_TO_IMAGE:
	case UMGPU_OP_CMD_COPY_IMAGE_TO_BUFFER: {
		NEED(struct umgpu_cmd_copy_buffer_image);
		const struct umgpu_cmd_copy_buffer_image *r = (const void *)h;
		struct obj *bo = buf_of(s, r->buffer), *io = get(s, r->image, OT_IMG);
		if (!bo || !io || !r->nregions || r->nregions > 64 || sizeof(*r) + r->nregions * sizeof(r->r[0]) > h->size)
			FAIL(DE_INVAL, r->image);
		struct img *im = io->u.img;
		VkBufferImageCopy c[64];
		for (uint32_t i = 0; i < r->nregions; i++) {
			const struct umgpu_buffer_image_copy *x = &r->r[i];
			if (!sub_ok(im, &x->sub) || x->buffer_offset >= bo->u.buf.size || !x->w || !x->h || !x->d)
				FAIL(DE_INVAL, r->image);
			c[i] = (VkBufferImageCopy){ x->buffer_offset, x->row_length, x->image_height, sub_layers(im, &x->sub),
			                            { x->x, x->y, x->z }, { x->w, x->h, x->d } };
		}
		if (h->op == UMGPU_OP_CMD_COPY_BUFFER_TO_IMAGE)
			VK->vkCmdCopyBufferToImage(cb, bo->u.buf.vk, im->vk, VK_IMAGE_LAYOUT_GENERAL, r->nregions, c);
		else
			VK->vkCmdCopyImageToBuffer(cb, im->vk, VK_IMAGE_LAYOUT_GENERAL, bo->u.buf.vk, r->nregions, c);
		break;
	}
	case UMGPU_OP_CMD_COPY_IMAGE: {
		NEED(struct umgpu_cmd_copy_image);
		const struct umgpu_cmd_copy_image *r = (const void *)h;
		struct obj *a = get(s, r->src, OT_IMG), *b = get(s, r->dst, OT_IMG);
		if (!a || !b || !r->nregions || r->nregions > 64 || sizeof(*r) + r->nregions * sizeof(r->r[0]) > h->size)
			FAIL(DE_INVAL, r->src);
		VkImageCopy c[64];
		for (uint32_t i = 0; i < r->nregions; i++) {
			const struct umgpu_image_copy *x = &r->r[i];
			if (!sub_ok(a->u.img, &x->src_sub) || !sub_ok(b->u.img, &x->dst_sub))
				FAIL(DE_INVAL, r->src);
			c[i] = (VkImageCopy){ sub_layers(a->u.img, &x->src_sub), { x->src_x, x->src_y, x->src_z },
			                      sub_layers(b->u.img, &x->dst_sub), { x->dst_x, x->dst_y, x->dst_z }, { x->w, x->h, x->d } };
		}
		VK->vkCmdCopyImage(cb, a->u.img->vk, VK_IMAGE_LAYOUT_GENERAL, b->u.img->vk, VK_IMAGE_LAYOUT_GENERAL, r->nregions, c);
		break;
	}
	case UMGPU_OP_CMD_BLIT_IMAGE: {
		NEED(struct umgpu_cmd_blit_image);
		const struct umgpu_cmd_blit_image *r = (const void *)h;
		struct obj *a = get(s, r->src, OT_IMG), *b = get(s, r->dst, OT_IMG);
		if (!a || !b || r->filter > 1 || !r->nregions || r->nregions > 64 ||
		    sizeof(*r) + r->nregions * sizeof(r->r[0]) > h->size)
			FAIL(DE_INVAL, r->src);
		VkImageBlit c[64];
		for (uint32_t i = 0; i < r->nregions; i++) {
			const struct umgpu_image_blit *x = &r->r[i];
			if (!sub_ok(a->u.img, &x->src_sub) || !sub_ok(b->u.img, &x->dst_sub))
				FAIL(DE_INVAL, r->src);
			c[i] = (VkImageBlit){ sub_layers(a->u.img, &x->src_sub),
				{ { x->src0[0], x->src0[1], x->src0[2] }, { x->src1[0], x->src1[1], x->src1[2] } },
				sub_layers(b->u.img, &x->dst_sub),
				{ { x->dst0[0], x->dst0[1], x->dst0[2] }, { x->dst1[0], x->dst1[1], x->dst1[2] } } };
		}
		VK->vkCmdBlitImage(cb, a->u.img->vk, VK_IMAGE_LAYOUT_GENERAL, b->u.img->vk, VK_IMAGE_LAYOUT_GENERAL,
		                   r->nregions, c, (VkFilter)r->filter);
		break;
	}
	case UMGPU_OP_CMD_FILL_BUFFER: {
		NEED(struct umgpu_cmd_fill_buffer);
		const struct umgpu_cmd_fill_buffer *r = (const void *)h;
		struct obj *bo = buf_of(s, r->buffer);
		if (!bo || (r->offset & 3) || r->offset >= bo->u.buf.size || (r->size != VK_WHOLE_SIZE &&
		    ((r->size & 3) || !r->size || r->size > bo->u.buf.size - r->offset)))
			FAIL(DE_INVAL, r->buffer);
		VK->vkCmdFillBuffer(cb, bo->u.buf.vk, r->offset, r->size, r->data);
		break;
	}
	case UMGPU_OP_CMD_UPDATE_BUFFER: {
		NEED(struct umgpu_cmd_update_buffer);
		const struct umgpu_cmd_update_buffer *r = (const void *)h;
		struct obj *bo = buf_of(s, r->buffer);
		if (!bo || !r->size || r->size > 65536 || (r->size & 3) || (r->offset & 3) || r->size > h->size - sizeof(*r) ||
		    r->offset >= bo->u.buf.size || r->size > bo->u.buf.size - r->offset)
			FAIL(DE_INVAL, r->buffer);
		VK->vkCmdUpdateBuffer(cb, bo->u.buf.vk, r->offset, r->size, r + 1);
		break;
	}
	case UMGPU_OP_CMD_CLEAR_COLOR_IMAGE: {
		NEED(struct umgpu_cmd_clear_color_image);
		const struct umgpu_cmd_clear_color_image *r = (const void *)h;
		struct obj *io = get(s, r->image, OT_IMG);
		if (!io || io->u.img->aspect != VK_IMAGE_ASPECT_COLOR_BIT)
			FAIL(DE_INVAL, r->image);
		VkClearColorValue cv;
		memcpy(&cv, &r->color, sizeof(cv));
		VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, r->base_mip, r->mip_count ? r->mip_count : VK_REMAINING_MIP_LEVELS,
		                               r->base_layer, r->layer_count ? r->layer_count : VK_REMAINING_ARRAY_LAYERS };
		if (r->base_mip >= io->u.img->mips || r->base_layer >= io->u.img->layers)
			FAIL(DE_INVAL, r->image);
		VK->vkCmdClearColorImage(cb, io->u.img->vk, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
		break;
	}
	case UMGPU_OP_CMD_BARRIER: {
		NEED(struct umgpu_cmd_barrier);
		const struct umgpu_cmd_barrier *r = (const void *)h;
		global_barrier(d, cb, r->src_stages, r->src_access, r->dst_stages, r->dst_access);
		break;
	}
	case UMGPU_OP_CMD_GENERATE_MIPMAPS: {
		NEED(struct umgpu_cmd_generate_mipmaps);
		const struct umgpu_cmd_generate_mipmaps *r = (const void *)h;
		struct obj *io = get(s, r->image, OT_IMG);
		if (!io)
			FAIL(DE_NOENT, r->image);
		struct img *im = io->u.img;
		for (uint32_t m = 1; m < im->mips; m++) {
			global_barrier(d, cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
			               VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
			int32_t sw = (int32_t)(im->w >> (m - 1)), sh = (int32_t)(im->h >> (m - 1));
			int32_t dw = (int32_t)(im->w >> m), dh = (int32_t)(im->h >> m);
			VkImageBlit b = { { im->aspect, m - 1, 0, im->layers }, { { 0, 0, 0 }, { sw ? sw : 1, sh ? sh : 1, 1 } },
			                  { im->aspect, m, 0, im->layers }, { { 0, 0, 0 }, { dw ? dw : 1, dh ? dh : 1, 1 } } };
			VK->vkCmdBlitImage(cb, im->vk, VK_IMAGE_LAYOUT_GENERAL, im->vk, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_LINEAR);
		}
		break;
	}
	default:
		FAIL(DE_NOTSUP, 0);
	}
}

void exec_record(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h, int in_stream)
{
	if (h->op >= UMGPU_OP_CMD_BEGIN_RENDERING && h->op <= UMGPU_OP_CMD_MAX) {
		exec_cmd(d, s, h);
		return;
	}
	switch (h->op) {
	case UMGPU_OP_NOP: break;
	case UMGPU_OP_DESTROY: op_destroy(d, s, h); break;
	case UMGPU_OP_MEMORY_ALLOC: op_memory_alloc(d, s, h); break;
	case UMGPU_OP_BUFFER_CREATE: op_buffer_create(d, s, h); break;
	case UMGPU_OP_IMAGE_CREATE: op_image_create(d, s, h); break;
	case UMGPU_OP_IMAGE_VIEW_CREATE: op_image_view_create(d, s, h); break;
	case UMGPU_OP_SAMPLER_CREATE: op_sampler_create(d, s, h); break;
	case UMGPU_OP_SHADER_MODULE_CREATE: op_shader_module_create(d, s, h); break;
	case UMGPU_OP_SET_LAYOUT_CREATE: op_set_layout_create(d, s, h); break;
	case UMGPU_OP_PIPELINE_LAYOUT_CREATE: op_pipeline_layout_create(d, s, h); break;
	case UMGPU_OP_GRAPHICS_PIPELINE_CREATE: op_graphics_pipeline_create(d, s, h); break;
	case UMGPU_OP_COMPUTE_PIPELINE_CREATE: op_compute_pipeline_create(d, s, h); break;
	case UMGPU_OP_SEMAPHORE_CREATE: op_semaphore_create(d, s, h); break;
	case UMGPU_OP_COMMAND_BUFFER_CREATE: op_command_buffer_create(d, s, h); break;
	case UMGPU_OP_RESOURCE_EXPORT: op_resource_export(d, s, h); break;
	case UMGPU_OP_RESOURCE_IMPORT: op_resource_import(d, s, h); break;
	case UMGPU_OP_CB_BEGIN: op_cb_begin(d, s, h); break;
	case UMGPU_OP_CB_END: op_cb_end(d, s, h); break;
	case UMGPU_OP_SUBMIT: op_submit(d, s, h); break;
	case UMGPU_OP_PRESENT: op_present(d, s, h); break;
	case UMGPU_OP_EXEC_STREAM: op_exec_stream(d, s, h, in_stream); break;
	case UMGPU_OP_SEMAPHORE_SIGNAL: op_semaphore_signal(d, s, h); break;
	case UMGPU_OP_MEMORY_FLUSH:
	case UMGPU_OP_MEMORY_INVALIDATE: op_memory_range(d, s, h); break;
	case UMGPU_OP_QUERY_FORMAT: op_query_format(d, s, h); break;
	default:
		slot_error(d, s, h->op < 0x20 ? DE_PERM : DE_NOTSUP, 0, h->op, 0);  /* kernel ops are not allowed here */
	}
}
