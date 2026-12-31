/*
 * umview: local live viewer for display0 (protocol: umshare.h). Connects to xnu-um's share= unix socket, maps the
 * guest RAM fd it receives (one read-only VMA), and presents straight from guest VRAM:
 *
 *   --vk      Vulkan: the scanned-out buffer is imported in place (VK_EXT_external_memory_host on the mapping; no
 *             CPU copy, no staging buffer) and only the damaged rectangles are DMA'd into a device image, the
 *             image a swapchain present would sample. Headless here: no WSI surface yet (planned: Wayland/X11).
 *   --check   CPU consumer: reads the damaged rectangles in place and checksums them (no Vulkan needed).
 *   --verify  with --vk: after each frame, read the device image back (test-only copy) and compare it with the
 *             guest buffer; exit 2 if the last frame mismatches (earlier ones may race a concurrent writer).
 *   --frames N  exit after N frames.  --quiet  no per-frame lines.
 *
 * Every frame is ACKed with its completion time, so xnu-um logs vblank -> presented latency.
 * Usage: umview [--vk|--check] [--verify] [--frames N] [--quiet] SOCKET
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umshare.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

static uint64_t mono_ns(clockid_t c)
{
	struct timespec ts;
	clock_gettime(c, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---------------- Vulkan (dlopen'ed) ---------------- */
#define VKI(X) X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
	X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceQueueFamilyProperties) \
	X(vkGetPhysicalDeviceMemoryProperties) X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice) \
	X(vkGetDeviceProcAddr)
#define VKD(X) X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkQueueSubmit) X(vkDeviceWaitIdle) X(vkAllocateMemory) \
	X(vkFreeMemory) X(vkMapMemory) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) \
	X(vkBindBufferMemory) X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
	X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) \
	X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) \
	X(vkCmdCopyImageToBuffer) X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) \
	X(vkGetMemoryHostPointerPropertiesEXT)

struct vkimp { const uint8_t *base; uint64_t off, len; VkDeviceMemory mem; VkBuffer buf; };

static struct {
	void *lib;
	PFN_vkGetInstanceProcAddr gipa;
	PFN_vkCreateInstance vkCreateInstance;
#define X(f) PFN_##f f;
	VKI(X) VKD(X)
#undef X
	VkInstance inst;
	VkPhysicalDevice pd;
	VkPhysicalDeviceMemoryProperties mp;
	VkDevice dev;
	VkQueue q;
	VkCommandPool pool;
	VkCommandBuffer cb;
	VkFence fence;
	VkDeviceSize align;
	VkImage img;
	VkDeviceMemory img_mem;
	uint32_t iw, ih;
	int img_fresh;
	struct vkimp imp[8];
	uint32_t nimp;
	VkBuffer rb;                 /* --verify readback */
	VkDeviceMemory rb_mem;
	void *rb_ptr;
	char name[256];
} V;

static int memtype(uint32_t bits, VkMemoryPropertyFlags want)
{
	for (uint32_t i = 0; i < V.mp.memoryTypeCount; i++)
		if ((bits & (1u << i)) && (V.mp.memoryTypes[i].propertyFlags & want) == want)
			return (int)i;
	return -1;
}

static int vk_init(const char **why)
{
	V.lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
	if (!V.lib && (*why = "libvulkan.so.1 not found"))
		return -1;
	*(void **)&V.gipa = dlsym(V.lib, "vkGetInstanceProcAddr");
	V.vkCreateInstance = (PFN_vkCreateInstance)V.gipa(NULL, "vkCreateInstance");
	VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "umview",
	                          .apiVersion = VK_API_VERSION_1_1 };
	VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
	if (!V.vkCreateInstance || V.vkCreateInstance(&ici, NULL, &V.inst) != VK_SUCCESS) {
		*why = "vkCreateInstance failed";
		return -1;
	}
#define X(f) V.f = (PFN_##f)V.gipa(V.inst, #f);
	VKI(X)
#undef X
	uint32_t n = 8;
	VkPhysicalDevice pds[8];
	V.vkEnumeratePhysicalDevices(V.inst, &n, pds);
	for (uint32_t i = 0; i < n && !V.pd; i++) {
		uint32_t ne = 0;
		V.vkEnumerateDeviceExtensionProperties(pds[i], NULL, &ne, NULL);
		VkExtensionProperties *e = calloc(ne ? ne : 1, sizeof(*e));
		V.vkEnumerateDeviceExtensionProperties(pds[i], NULL, &ne, e);
		for (uint32_t k = 0; k < ne; k++)
			if (!strcmp(e[k].extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME))
				V.pd = pds[i];
		free(e);
	}
	if (!V.pd && (*why = "no Vulkan device with VK_EXT_external_memory_host"))
		return -1;
	VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
	VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &hp };
	V.vkGetPhysicalDeviceProperties2(V.pd, &p2);
	V.align = hp.minImportedHostPointerAlignment;
	snprintf(V.name, sizeof(V.name), "%s", p2.properties.deviceName);
	V.vkGetPhysicalDeviceMemoryProperties(V.pd, &V.mp);
	uint32_t nq = 0, qf = UINT32_MAX;
	V.vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, NULL);
	VkQueueFamilyProperties qp[16];
	if (nq > 16) nq = 16;
	V.vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, qp);
	for (uint32_t i = 0; i < nq && qf == UINT32_MAX; i++)
		if (qp[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_TRANSFER_BIT))
			qf = i;
	float prio = 1;
	VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qf,
	                                .queueCount = 1, .pQueuePriorities = &prio };
	const char *ext[] = { VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME };
	VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
	                           .pQueueCreateInfos = &qci, .enabledExtensionCount = 1, .ppEnabledExtensionNames = ext };
	if (V.vkCreateDevice(V.pd, &dci, NULL, &V.dev) != VK_SUCCESS && (*why = "vkCreateDevice failed"))
		return -1;
#define X(f) V.f = (PFN_##f)V.vkGetDeviceProcAddr(V.dev, #f); if (!V.f) { *why = "missing " #f; return -1; }
	VKD(X)
#undef X
	V.vkGetDeviceQueue(V.dev, qf, 0, &V.q);
	VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
	                                .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qf };
	VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	                                    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
	VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	if (V.vkCreateCommandPool(V.dev, &pci, NULL, &V.pool) != VK_SUCCESS || (cai.commandPool = V.pool, 0) ||
	    V.vkAllocateCommandBuffers(V.dev, &cai, &V.cb) != VK_SUCCESS || V.vkCreateFence(V.dev, &fci, NULL, &V.fence)) {
		*why = "command pool/buffer/fence";
		return -1;
	}
	return 0;
}

/* import [off, off+len) of the mapped guest RAM as a VkBuffer, in place (cached per buffer location) */
static struct vkimp *vk_import(uint8_t *base, uint64_t fd_size, uint64_t off, uint64_t len)
{
	uint64_t a = V.align ? V.align : 4096;
	uint64_t lo = off & ~(a - 1), hi = (off + len + a - 1) & ~(a - 1);
	if (hi > fd_size)
		return NULL;
	for (uint32_t i = 0; i < V.nimp; i++)
		if (V.imp[i].base == base && V.imp[i].off == lo && V.imp[i].len >= hi - lo)
			return &V.imp[i];
	if (V.nimp == 8)
		return NULL;
	VkMemoryHostPointerPropertiesEXT hpp = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
	if (V.vkGetMemoryHostPointerPropertiesEXT(V.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
	                                          base + lo, &hpp) != VK_SUCCESS)
		return NULL;
	VkExternalMemoryBufferCreateInfo ebi = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
	                                         .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
	VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &ebi, .size = hi - lo,
	                           .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
	struct vkimp *m = &V.imp[V.nimp];
	if (V.vkCreateBuffer(V.dev, &bci, NULL, &m->buf) != VK_SUCCESS)
		return NULL;
	VkMemoryRequirements mr;
	V.vkGetBufferMemoryRequirements(V.dev, m->buf, &mr);
	int t = memtype(mr.memoryTypeBits & hpp.memoryTypeBits, 0);
	VkImportMemoryHostPointerInfoEXT imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
		.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = base + lo };
	VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp,
	                             .allocationSize = hi - lo, .memoryTypeIndex = (uint32_t)t };
	if (t < 0 || V.vkAllocateMemory(V.dev, &mai, NULL, &m->mem) != VK_SUCCESS ||
	    V.vkBindBufferMemory(V.dev, m->buf, m->mem, 0) != VK_SUCCESS) {
		V.vkDestroyBuffer(V.dev, m->buf, NULL);
		return NULL;
	}
	m->base = base;
	m->off = lo;
	m->len = hi - lo;
	V.nimp++;
	return m;
}

/* forget the imports of a mapping that is about to go away (a replaced segment view) */
static void vk_drop_base(const uint8_t *base)
{
	for (uint32_t i = 0; i < V.nimp;) {
		if (V.imp[i].base != base) {
			i++;
			continue;
		}
		V.vkDeviceWaitIdle(V.dev);
		V.vkDestroyBuffer(V.dev, V.imp[i].buf, NULL);
		V.vkFreeMemory(V.dev, V.imp[i].mem, NULL);
		V.imp[i] = V.imp[--V.nimp];
	}
}

/* v2 segment list -> one read-only view of the same pages of the fd (MAP_FIXED per piece); NULL if malformed */
static uint8_t *seg_view(int fd, uint64_t fd_size, const struct umshare_seg *sg, uint32_t n, uint64_t need,
                         uint64_t *len_out)
{
	const uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
	uint64_t total = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint64_t l = (sg[i].len + pg - 1) / pg * pg;
		if ((sg[i].off % pg) || !sg[i].len || (i + 1 < n && (sg[i].len % pg)) || sg[i].off > fd_size ||
		    l > fd_size - sg[i].off)
			return NULL;
		total += l;
	}
	if (total < need || total > fd_size)
		return NULL;
	uint8_t *va = mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (va == MAP_FAILED)
		return NULL;
	uint64_t off = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint64_t l = (sg[i].len + pg - 1) / pg * pg;
		if (mmap(va + off, l, PROT_READ, MAP_SHARED | MAP_FIXED, fd, (off_t)sg[i].off) == MAP_FAILED) {
			munmap(va, total);
			return NULL;
		}
		off += l;
	}
	*len_out = total;
	return va;
}

static int vk_target(uint32_t w, uint32_t h, int verify)
{
	if (V.img && V.iw == w && V.ih == h)
		return 0;
	if (V.img) {
		V.vkDeviceWaitIdle(V.dev);
		V.vkDestroyImage(V.dev, V.img, NULL);
		V.vkFreeMemory(V.dev, V.img_mem, NULL);
		V.img = VK_NULL_HANDLE;
	}
	VkImageCreateInfo ic = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
		.format = VK_FORMAT_B8G8R8A8_UNORM, .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1,
		.samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
		.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
	if (V.vkCreateImage(V.dev, &ic, NULL, &V.img) != VK_SUCCESS)
		return -1;
	VkMemoryRequirements mr;
	V.vkGetImageMemoryRequirements(V.dev, V.img, &mr);
	VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
	                             .memoryTypeIndex = (uint32_t)memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
	if (V.vkAllocateMemory(V.dev, &mai, NULL, &V.img_mem) != VK_SUCCESS || V.vkBindImageMemory(V.dev, V.img, V.img_mem, 0))
		return -1;
	V.iw = w;
	V.ih = h;
	V.img_fresh = 1;
	if (verify) {   /* test-only readback buffer, sized for this mode */
		if (V.rb) {
			V.vkDestroyBuffer(V.dev, V.rb, NULL);
			V.vkFreeMemory(V.dev, V.rb_mem, NULL);
		}
		VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)w * h * 4,
		                           .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
		V.vkCreateBuffer(V.dev, &bci, NULL, &V.rb);
		V.vkGetBufferMemoryRequirements(V.dev, V.rb, &mr);
		mai.allocationSize = mr.size;
		mai.memoryTypeIndex = (uint32_t)memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
		                                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
		if (V.vkAllocateMemory(V.dev, &mai, NULL, &V.rb_mem) || V.vkBindBufferMemory(V.dev, V.rb, V.rb_mem, 0) ||
		    V.vkMapMemory(V.dev, V.rb_mem, 0, VK_WHOLE_SIZE, 0, &V.rb_ptr))
			return -1;
	}
	return 0;
}

static void barrier(VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da)
{
	VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = sa, .dstAccessMask = da,
		.oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = V.img,
		.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
	V.vkCmdPipelineBarrier(V.cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
	                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

/* one frame: DMA the damaged rects from the imported guest buffer into the device image. Returns bytes moved. */
static int64_t vk_frame(uint8_t *base, const struct umshare_hello *hl, const struct umshare_frame *f, int verify)
{
	if (f->px_off == UMSHARE_NO_PIXELS || (f->format != UMDISP_FMT_XRGB8888 && f->format != UMDISP_FMT_ARGB8888))
		return -1;
	if (vk_target(f->width, f->height, verify))
		return -1;
	struct vkimp *m = vk_import(base, hl->fd_size, f->px_off, (uint64_t)f->stride * f->src_h);
	if (!m)
		return -1;
	VkBufferImageCopy rg[UMSHARE_MAX_DAMAGE];
	uint32_t n = 0;
	int64_t bytes = 0;
	for (uint32_t i = 0; i < f->ndamage && i < UMSHARE_MAX_DAMAGE; i++) {
		struct umdisp_rect r = f->damage[i];
		/* to screen space, clipped to the image */
		int32_t sx0 = r.x0 + f->plane_x, sy0 = r.y0 + f->plane_y, sx1 = r.x1 + f->plane_x, sy1 = r.y1 + f->plane_y;
		if (sx0 < 0) { r.x0 -= sx0; sx0 = 0; }
		if (sy0 < 0) { r.y0 -= sy0; sy0 = 0; }
		if (sx1 > (int32_t)f->width) sx1 = (int32_t)f->width;
		if (sy1 > (int32_t)f->height) sy1 = (int32_t)f->height;
		if (sx1 <= sx0 || sy1 <= sy0)
			continue;
		rg[n] = (VkBufferImageCopy){ .bufferOffset = f->px_off - m->off + (uint64_t)r.y0 * f->stride + (uint64_t)r.x0 * 4,
			.bufferRowLength = f->stride / 4, .bufferImageHeight = 0,
			.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
			.imageOffset = { sx0, sy0, 0 }, .imageExtent = { (uint32_t)(sx1 - sx0), (uint32_t)(sy1 - sy0), 1 } };
		bytes += (int64_t)(sx1 - sx0) * (sy1 - sy0) * 4;
		n++;
	}
	VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	                                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	V.vkResetCommandBuffer(V.cb, 0);
	V.vkBeginCommandBuffer(V.cb, &bi);
	if (V.img_fresh) {
		barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
		V.img_fresh = 0;
	}
	if (n)
		V.vkCmdCopyBufferToImage(V.cb, m->buf, V.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, rg);
	if (verify) {
		barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
		VkBufferImageCopy all = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
		                          .imageExtent = { V.iw, V.ih, 1 } };
		V.vkCmdCopyImageToBuffer(V.cb, V.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.rb, 1, &all);
		barrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
	}
	V.vkEndCommandBuffer(V.cb);
	VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &V.cb };
	V.vkResetFences(V.dev, 1, &V.fence);
	if (V.vkQueueSubmit(V.q, 1, &si, V.fence) != VK_SUCCESS ||
	    V.vkWaitForFences(V.dev, 1, &V.fence, VK_TRUE, 5000000000ull) != VK_SUCCESS)
		return -1;
	return bytes;
}

/* --verify: the device image equals the guest buffer (X/alpha byte ignored) where the plane covers the screen */
static int vk_verify(const uint8_t *base, const struct umshare_frame *f)
{
	const uint32_t *img = V.rb_ptr;
	for (uint32_t y = 0; y < f->src_h; y++) {
		int32_t sy = (int32_t)y + f->plane_y;
		if (sy < 0 || sy >= (int32_t)V.ih)
			continue;
		const uint32_t *src = (const uint32_t *)(const void *)(base + f->px_off + (uint64_t)y * f->stride);
		for (uint32_t x = 0; x < f->src_w; x++) {
			int32_t sx = (int32_t)x + f->plane_x;
			if (sx < 0 || sx >= (int32_t)V.iw)
				continue;
			uint32_t a = img[(size_t)sy * V.iw + (uint32_t)sx] & 0xffffff, b = src[x] & 0xffffff;
			if (a != b) {
				fprintf(stderr, "umview: verify mismatch at (%d,%d): image %06x guest %06x (frame %llu)\n", sx, sy, a, b,
				        (unsigned long long)f->seq);
				return -1;
			}
		}
	}
	return 0;
}

/* ---------------- CPU consumer ---------------- */
static uint64_t check_frame(const uint8_t *base, const struct umshare_frame *f, int64_t *bytes)
{
	uint64_t h = 0;
	*bytes = 0;
	if (f->px_off == UMSHARE_NO_PIXELS)
		return 0;
	for (uint32_t i = 0; i < f->ndamage && i < UMSHARE_MAX_DAMAGE; i++) {
		const struct umdisp_rect *r = &f->damage[i];
		for (int32_t y = r->y0; y < r->y1; y++) {
			const uint32_t *row = (const uint32_t *)(const void *)(base + f->px_off + (uint64_t)y * f->stride);
			for (int32_t x = r->x0; x < r->x1; x++)
				h = (h ^ row[x]) * 0x100000001b3ull;
		}
		*bytes += (int64_t)(r->x1 - r->x0) * (r->y1 - r->y0) * 4;
	}
	return h;
}

int main(int argc, char **argv)
{
	int use_vk = 0, verify = 0, quiet = 0;
	long frames = -1;
	const char *path = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--vk")) use_vk = 1;
		else if (!strcmp(argv[i], "--check")) use_vk = 0;
		else if (!strcmp(argv[i], "--verify")) verify = 1;
		else if (!strcmp(argv[i], "--quiet")) quiet = 1;
		else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atol(argv[++i]);
		else path = argv[i];
	}
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	if (!path || strlen(path) >= sizeof(sa.sun_path)) {
		fprintf(stderr, "usage: umview [--vk|--check] [--verify] [--frames N] [--quiet] SOCKET\n");
		return 1;
	}
	memcpy(sa.sun_path, path, strlen(path) + 1);
	int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	int tries = 0;
	while (connect(s, (struct sockaddr *)&sa, sizeof(sa))) {
		if (++tries > 9000) {  /* xnu-um opens display0 late in the boot: wait up to 15 min */
			perror("umview: connect");
			return 1;
		}
		usleep(100000);
	}
	struct umshare_hello hl;
	union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u;
	struct iovec iov = { &hl, sizeof(hl) };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
	int fd = -1;
	if (recvmsg(s, &mh, MSG_CMSG_CLOEXEC) != (ssize_t)sizeof(hl) || hl.magic != UMSHARE_MAGIC ||
	    hl.version != UMSHARE_VERSION) {
		fprintf(stderr, "umview: bad hello\n");
		return 1;
	}
	struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
	if (c && c->cmsg_type == SCM_RIGHTS)
		memcpy(&fd, CMSG_DATA(c), sizeof(int));
	/* one read-only shared mapping of all of guest RAM: page cache pages of the memfd, write-back cached, the same
	   physical pages the guest renders into. Untouched pages cost nothing. */
	uint8_t *base = fd >= 0 ? mmap(NULL, hl.fd_size, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
	if (base == MAP_FAILED) {
		perror("umview: mmap guest RAM");
		return 1;
	}
	const char *why = NULL;
	if (use_vk && vk_init(&why)) {
		fprintf(stderr, "umview: Vulkan: %s\n", why);
		return 1;
	}
	fprintf(stderr, "umview: connected; guest RAM %llu MiB mapped read-only at %p (fd %s), display shm at +%#llx; %s%s\n",
	        (unsigned long long)(hl.fd_size >> 20), (void *)base, hl.flags & UMSHARE_HELLO_RW ? "rw" : "ro",
	        (unsigned long long)hl.shm_off, use_vk ? "Vulkan host-pointer import on " : "CPU check", use_vk ? V.name : "");
	uint64_t n = 0, sum_bytes = 0, sum_cpu = 0, sum_lat = 0, max_lat = 0, sum_px = 0;
	int rc = 0, vbad = 0;
	uint64_t nbad = 0, nviews = 0, nsegframes = 0;
	/* v2: the current segment view (one per list) */
	uint8_t *pv = NULL;
	uint64_t pv_len = 0;
	uint32_t pv_gen = 0;
	static union {
		struct umshare_frame f;
		uint8_t raw[sizeof(struct umshare_frame) + UMSHARE_MAX_SEGS * sizeof(struct umshare_seg)];
	} msg;
	while (frames < 0 || (long)n < frames) {
		ssize_t r = recv(s, &msg, sizeof(msg), 0);
		struct umshare_frame f = msg.f;
		if (r < (ssize_t)sizeof(f) || f.type != UMSHARE_FRAME || f.nsegs > UMSHARE_MAX_SEGS ||
		    r != (ssize_t)(sizeof(f) + (size_t)f.nsegs * sizeof(struct umshare_seg)))
			break;
		const uint8_t *fb = base;
		struct umshare_hello hv = hl;
		if (f.px_off == UMSHARE_SEGS) {
			if (f.nsegs) {
				uint64_t nl = 0;
				uint8_t *nv = seg_view(fd, hl.fd_size, (const struct umshare_seg *)(const void *)(msg.raw + sizeof(f)),
				                       f.nsegs, (uint64_t)f.stride * f.src_h, &nl);
				if (pv) {
					if (use_vk)
						vk_drop_base(pv);
					munmap(pv, pv_len);
				}
				pv = nv;
				pv_len = nl;
				pv_gen = nv ? f.seg_gen : 0;
				nviews += nv != NULL;
			}
			if (pv && pv_gen == f.seg_gen) {
				fb = pv;
				hv.fd_size = pv_len;
				f.px_off = 0;
				nsegframes++;
			} else {
				f.px_off = UMSHARE_NO_PIXELS;   /* a list we never got (or a malformed one) */
			}
		}
		uint64_t c0 = mono_ns(CLOCK_THREAD_CPUTIME_ID);
		int64_t bytes = 0;
		uint64_t h = 0;
		if (use_vk) {
			bytes = vk_frame((uint8_t *)fb, &hv, &f, verify);
			if (bytes < 0) {
				fprintf(stderr, "umview: frame %llu: Vulkan import/upload failed (px_off %#llx)\n",
				        (unsigned long long)f.seq, (unsigned long long)f.px_off);
				bytes = 0;
			} else if (verify) {
				vbad = vk_verify(fb, &f) != 0;   /* a write racing the upload shows here once; it must heal */
				nbad += (uint64_t)vbad;
			}
		} else {
			h = check_frame(fb, &f, &bytes);
		}
		uint64_t done = mono_ns(CLOCK_MONOTONIC), cpu = mono_ns(CLOCK_THREAD_CPUTIME_ID) - c0;
		struct umshare_ack a = { .type = UMSHARE_ACK, .seq = f.seq, .done_ns = done, .upload_bytes = (uint64_t)bytes,
		                         .cpu_ns = cpu };
		send(s, &a, sizeof(a), MSG_NOSIGNAL);
		uint64_t lat = done - f.vblank_ns, px = (uint64_t)bytes / 4;
		n++;
		sum_bytes += (uint64_t)bytes;
		sum_cpu += cpu;
		sum_lat += lat;
		sum_px += px;
		if (lat > max_lat) max_lat = lat;
		if (!quiet)
			printf("frame %llu: %ux%u damage %u rects %llu px, moved %lld B, cpu %llu us, vblank->done %llu us%s%s\n",
			       (unsigned long long)f.seq, f.width, f.height, f.ndamage, (unsigned long long)px, (long long)bytes,
			       (unsigned long long)(cpu / 1000), (unsigned long long)(lat / 1000),
			       f.cursor_enable ? " cursor" : "", use_vk ? "" : (h ? " (checksummed)" : ""));
	}
	if (verify) {
		printf("umview: verify: %s (%llu transient mismatching frames)\n", vbad ? "LAST FRAME MISMATCHES" : "last frame matches guest memory",
		       (unsigned long long)nbad);
		if (vbad)
			rc = 2;
	}
	if (n)
		printf("umview: %llu frames; per frame: damage %llu px, %s %llu B, viewer cpu %llu us, vblank->done avg %llu us max %llu us; "
		       "CPU copies by viewer: 0 B\n", (unsigned long long)n, (unsigned long long)(sum_px / n),
		       use_vk ? "GPU DMA" : "read in place", (unsigned long long)(sum_bytes / n),
		       (unsigned long long)(sum_cpu / n / 1000), (unsigned long long)(sum_lat / n / 1000),
		       (unsigned long long)(max_lat / 1000));
	if (nsegframes)
		printf("umview: %llu frames from segment lists (v2), %llu views built\n", (unsigned long long)nsegframes,
		       (unsigned long long)nviews);
	fflush(stdout);
	return rc;
}
