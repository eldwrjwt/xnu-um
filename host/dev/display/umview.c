/*
 * umview: local live viewer for display0 (protocol: umshare.h). Connects to xnu-um's share= unix socket, maps the
 * guest RAM fd it receives (one read-only VMA), and presents straight from guest VRAM:
 *
 *   --vk      Vulkan: the scanned-out buffer is imported in place (VK_EXT_external_memory_host on the mapping; no
 *             CPU copy, no staging buffer) and only the damaged rectangles are DMA'd into a device image, the
 *             image a swapchain present would sample. Headless: there is no WSI surface.
 *   --check   CPU consumer: reads the damaged rectangles in place and checksums them (no Vulkan needed).
 *   --verify  with --vk: after each frame, read the device image back (test-only copy) and compare it with the
 *             guest buffer; exit 2 if the last frame mismatches (earlier ones may race a concurrent writer).
 *   --window  a resizable SDL2 window on the user's screen (libSDL2 is dlopen'ed; no GPU or Vulkan needed): the
 *             damaged rectangles are uploaded from the mapping into one streaming texture, the guest's pointer plane
 *             is drawn over it, and the frame is ACKed after the present. Keys, the pointer, buttons and the wheel
 *             go back to the guest (v3 INPUT messages) when xnu-um takes them; losing the focus releases everything.
 *             Closing the window ends this viewer only; the guest goes on, and a new umview can connect.
 *   --events FILE  with --window, test aid: after the first frame, feed the window these SDL events, one per line:
 *             key USAGE 0|1, motion X Y, button SDLBUTTON 0|1, wheel X Y, focuslost, close.
 *   --frames N  exit after N frames.  --quiet  no per-frame lines.
 *
 * Every frame is ACKed with its completion time, so xnu-um logs vblank -> presented latency.
 * Usage: umview [--vk|--check|--window] [--verify] [--events FILE] [--frames N] [--quiet] SOCKET
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umshare.h"

#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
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

/* ---------------- SDL window (--window) ---------------- */
#include "umsdl.h"

static struct {
	struct umsdl sdl;
	void *win, *ren, *tex, *ctex;
	uint32_t tw, th;             /* the texture: the screen mode */
	int blend_pm;                /* the premultiplied blend mode for the pointer */
	int input;                   /* xnu-um takes INPUT messages (v3) */
	int sock;
	int said_no_px, said_fmt, said_geom;
	uint64_t inputs, ninputs_dropped;
	/* the last frame's pointer plane, for a redraw without a frame */
	int cur_on;
	int32_t cx, cy;
	uint32_t cw, ch, cgen;
	int cur_loaded;
} WN;

static int win_init(int sock, const struct umshare_hello *hl)
{
	if (umsdl_load(&WN.sdl, 1)) {
		fprintf(stderr, "umview: --window needs SDL2 (libSDL2-2.0.so.0), which was not found\n");
		return -1;
	}
	WN.sdl.SetHint("SDL_RENDER_SCALE_QUALITY", "linear");
	if (WN.sdl.Init(SDL_INIT_VIDEO) != 0) {
		fprintf(stderr, "umview: SDL video: %s\n", WN.sdl.GetError());
		return -1;
	}
	WN.sock = sock;
	WN.input = (hl->flags & UMSHARE_HELLO_INPUT) != 0;
	WN.blend_pm = SDL_BLENDMODE_BLEND;
	if (WN.sdl.ComposeCustomBlendMode)   /* the pointer image is premultiplied */
		WN.blend_pm = WN.sdl.ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
		                                            SDL_BLENDOPERATION_ADD, SDL_BLENDFACTOR_ONE,
		                                            SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA, SDL_BLENDOPERATION_ADD);
	fprintf(stderr, "umview: window: keyboard and mouse %s\n",
	        WN.input ? "go to the guest" : "stay here (this xnu-um takes no input: share v2)");
	return 0;
}

static void win_close(void)
{
	if (WN.ctex) WN.sdl.DestroyTexture(WN.ctex);
	if (WN.tex) WN.sdl.DestroyTexture(WN.tex);
	if (WN.ren) WN.sdl.DestroyRenderer(WN.ren);
	if (WN.win) WN.sdl.DestroyWindow(WN.win);
	if (WN.sdl.lib) {
		WN.sdl.Quit();
		umsdl_unload(&WN.sdl);
	}
}

/* a window and a texture for the mode w x h (the texture cleared to black); 1 fresh, 0 as it was, -1 failed */
static int win_target(uint32_t w, uint32_t h)
{
	if (WN.tex && WN.tw == w && WN.th == h)
		return 0;
	if (!w || !h || w > 16384 || h > 16384)
		return -1;
	if (!WN.win) {
		WN.win = WN.sdl.CreateWindow("xnu-um", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, (int)w, (int)h,
		                             SDL_WINDOW_RESIZABLE);
		WN.ren = WN.win ? WN.sdl.CreateRenderer(WN.win, -1, 0) : NULL;
		if (!WN.ren) {
			fprintf(stderr, "umview: SDL window: %s\n", WN.sdl.GetError());
			return -1;
		}
		WN.sdl.ShowCursor(SDL_DISABLE);   /* over the window the guest's pointer is the one shown */
		WN.ctex = WN.sdl.CreateTexture(WN.ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
		                               (int)UMDISP_CURSOR_MAX, (int)UMDISP_CURSOR_MAX);
		if (WN.ctex)
			WN.sdl.SetTextureBlendMode(WN.ctex, WN.blend_pm);
	}
	if (WN.tex)
		WN.sdl.DestroyTexture(WN.tex);
	WN.tex = WN.sdl.CreateTexture(WN.ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, (int)w, (int)h);
	if (!WN.tex) {
		fprintf(stderr, "umview: SDL texture %ux%u: %s\n", w, h, WN.sdl.GetError());
		return -1;
	}
	WN.sdl.SetTextureBlendMode(WN.tex, SDL_BLENDMODE_NONE);   /* the X byte is not alpha */
	WN.sdl.RenderSetLogicalSize(WN.ren, (int)w, (int)h);       /* scaled into any window size, pointer mapped back */
	WN.tw = w;
	WN.th = h;
	uint32_t *zero = calloc(w, 4);
	if (zero) {
		for (uint32_t y = 0; y < h; y++) {
			SDL_Rect_ r = { 0, (int)y, (int)w, 1 };
			WN.sdl.UpdateTexture(WN.tex, &r, zero, (int)(w * 4));
		}
		free(zero);
	}
	return 1;
}

static void win_draw(void)
{
	WN.sdl.RenderClear(WN.ren);
	WN.sdl.RenderCopy(WN.ren, WN.tex, NULL, NULL);
	if (WN.cur_on && WN.cur_loaded && WN.ctex) {
		SDL_Rect_ src = { 0, 0, (int)WN.cw, (int)WN.ch }, dst = { WN.cx, WN.cy, (int)WN.cw, (int)WN.ch };
		WN.sdl.RenderCopy(WN.ren, WN.ctex, &src, &dst);
	}
	WN.sdl.RenderPresent(WN.ren);
}

/* --verify with --window: the rendered picture (before the pointer) equals the guest's plane where it covers the
   screen; read back with SDL_RenderReadPixels (test-only copy). Needs the window at 1:1 (the test's dummy driver):
   the readback is in window pixels. -1 mismatch or no readback. */
static int win_verify(const uint8_t *fb, const struct umshare_frame *f)
{
	int ow = 0, oh = 0;
	if (!WN.sdl.RenderReadPixels || !WN.sdl.GetRendererOutputSize || WN.sdl.GetRendererOutputSize(WN.ren, &ow, &oh) ||
	    ow != (int)WN.tw || oh != (int)WN.th) {
		fprintf(stderr, "umview: --verify: no readback at 1:1 (window %dx%d, screen %ux%u)\n", ow, oh, WN.tw, WN.th);
		return -1;
	}
	uint32_t *img = malloc((size_t)WN.tw * WN.th * 4);
	if (!img)
		return -1;
	WN.sdl.RenderClear(WN.ren);
	WN.sdl.RenderCopy(WN.ren, WN.tex, NULL, NULL);
	int rc = WN.sdl.RenderReadPixels(WN.ren, NULL, SDL_PIXELFORMAT_ARGB8888, img, (int)(WN.tw * 4)) ? -1 : 0;
	for (uint32_t y = 0; !rc && y < f->src_h; y++) {
		int32_t sy = (int32_t)y + f->plane_y;
		if (sy < 0 || sy >= (int32_t)WN.th)
			continue;
		const uint32_t *src = (const uint32_t *)(const void *)(fb + f->px_off + (uint64_t)y * f->stride);
		for (uint32_t x = 0; x < f->src_w; x++) {
			int32_t sx = (int32_t)x + f->plane_x;
			if (sx < 0 || sx >= (int32_t)WN.tw)
				continue;
			uint32_t a = img[(size_t)sy * WN.tw + (uint32_t)sx] & 0xffffff, b = src[x] & 0xffffff;
			if (a != b) {
				fprintf(stderr, "umview: window verify mismatch at (%d,%d): window %06x guest %06x (frame %llu)\n",
				        sx, sy, a, b, (unsigned long long)f->seq);
				rc = -1;
				break;
			}
		}
	}
	free(img);
	return rc;
}

/* one frame: upload the damaged rectangles (all of the plane into a fresh texture) from the mapping and present.
   fb/fb_size: where the pixels are (all of guest RAM, or a segment view); base/size: all of guest RAM (the pointer
   image). Returns the bytes uploaded, -1 if there is no window. */
static int64_t win_frame(const uint8_t *base, uint64_t size, const uint8_t *fb, uint64_t fb_size,
                         const struct umshare_frame *f, int verify, int *vbad)
{
	int fresh = win_target(f->width, f->height);
	if (fresh < 0)
		return -1;
	int64_t bytes = 0;
	int px_ok = f->px_off != UMSHARE_NO_PIXELS;
	if (!px_ok && !WN.said_no_px) {
		fprintf(stderr, "umview: the guest's picture is not in shared memory (px_off none: a GPU image or GPU window "
		        "pages); --window shows only what is; the pointer still moves\n");
		WN.said_no_px = 1;
	}
	if (px_ok && f->format != UMDISP_FMT_XRGB8888 && f->format != UMDISP_FMT_ARGB8888) {
		if (!WN.said_fmt)
			fprintf(stderr, "umview: pixel format %u cannot be shown (XRGB8888 or ARGB8888 only)\n", f->format);
		WN.said_fmt = 1;
		px_ok = 0;
	}
	if (px_ok && ((uint64_t)f->stride < (uint64_t)f->src_w * 4 || f->stride > (uint32_t)INT32_MAX ||
	              f->px_off > fb_size || (uint64_t)f->stride * f->src_h > fb_size - f->px_off)) {
		if (!WN.said_geom)
			fprintf(stderr, "umview: frame %llu: the plane does not fit the mapping; not shown\n",
			        (unsigned long long)f->seq);
		WN.said_geom = 1;
		px_ok = 0;
	}
	if (px_ok) {
		struct umdisp_rect all = { 0, 0, (int32_t)f->src_w, (int32_t)f->src_h };
		uint32_t n = fresh ? 1 : (f->ndamage < UMSHARE_MAX_DAMAGE ? f->ndamage : UMSHARE_MAX_DAMAGE);
		for (uint32_t i = 0; i < n; i++) {
			struct umdisp_rect r = fresh ? all : f->damage[i];
			/* in the plane, then on the screen */
			if (r.x0 < 0) r.x0 = 0;
			if (r.y0 < 0) r.y0 = 0;
			if (r.x1 > (int32_t)f->src_w) r.x1 = (int32_t)f->src_w;
			if (r.y1 > (int32_t)f->src_h) r.y1 = (int32_t)f->src_h;
			int64_t sx0 = (int64_t)r.x0 + f->plane_x, sy0 = (int64_t)r.y0 + f->plane_y;
			if (sx0 < 0) { r.x0 -= (int32_t)sx0; sx0 = 0; }
			if (sy0 < 0) { r.y0 -= (int32_t)sy0; sy0 = 0; }
			int64_t sx1 = (int64_t)r.x1 + f->plane_x, sy1 = (int64_t)r.y1 + f->plane_y;
			if (sx1 > (int64_t)f->width) sx1 = f->width;
			if (sy1 > (int64_t)f->height) sy1 = f->height;
			if (sx1 <= sx0 || sy1 <= sy0 || r.x1 <= r.x0 || r.y1 <= r.y0)
				continue;
			SDL_Rect_ d = { (int)sx0, (int)sy0, (int)(sx1 - sx0), (int)(sy1 - sy0) };
			WN.sdl.UpdateTexture(WN.tex, &d, fb + f->px_off + (uint64_t)r.y0 * f->stride + (uint64_t)r.x0 * 4,
			                     (int)f->stride);
			bytes += (int64_t)d.w * d.h * 4;
		}
	}
	/* the pointer plane: ARGB8888 premultiplied, UMDISP_CURSOR_MAX pixels a row */
	const uint64_t cst = UMDISP_CURSOR_MAX * 4;
	WN.cur_on = f->cursor_enable && f->cursor_w && f->cursor_h && f->cursor_w <= UMDISP_CURSOR_MAX &&
	            f->cursor_h <= UMDISP_CURSOR_MAX && f->cursor_off <= size &&
	            cst * (f->cursor_h - 1) + (uint64_t)f->cursor_w * 4 <= size - f->cursor_off;
	if (WN.cur_on) {
		if (!WN.cur_loaded || f->cursor_gen != WN.cgen || f->cursor_w != WN.cw || f->cursor_h != WN.ch) {
			SDL_Rect_ r = { 0, 0, (int)f->cursor_w, (int)f->cursor_h };
			if (WN.ctex)
				WN.sdl.UpdateTexture(WN.ctex, &r, base + f->cursor_off, (int)cst);
			WN.cur_loaded = 1;
			WN.cgen = f->cursor_gen;
		}
		WN.cx = f->cursor_x;
		WN.cy = f->cursor_y;
		WN.cw = f->cursor_w;
		WN.ch = f->cursor_h;
	}
	if (verify && px_ok)
		*vbad = win_verify(fb, f) != 0;
	win_draw();
	return bytes;
}

static void win_send(uint32_t kind, uint32_t code, int32_t value, int32_t x, int32_t y)
{
	if (!WN.input)
		return;
	struct umshare_input m = { .type = UMSHARE_INPUT, .kind = kind, .code = code, .value = value, .x = x, .y = y };
	if (send(WN.sock, &m, sizeof(m), MSG_NOSIGNAL) == (ssize_t)sizeof(m))
		WN.inputs++;
	else
		WN.ninputs_dropped++;
}

/* SDL events -> the guest. 1: the window was closed */
static int win_pump(void)
{
	SDL_Event_ e;
	int redraw = 0;
	while (WN.sdl.PollEvent(&e)) {
		struct umsdl_in u;
		switch (umsdl_event(&e, &u)) {
		case UMSDL_KEY:
			win_send(UMSHARE_IN_KEY, u.code, u.value, 0, 0);
			break;
		case UMSDL_POINTER:
			if (!WN.tw)
				break;
			if (u.x < 0) u.x = 0;
			if (u.y < 0) u.y = 0;
			if (u.x >= (int32_t)WN.tw) u.x = (int32_t)WN.tw - 1;
			if (u.y >= (int32_t)WN.th) u.y = (int32_t)WN.th - 1;
			win_send(UMSHARE_IN_POINTER, 0, 0, u.x, u.y);
			break;
		case UMSDL_BUTTON:
			win_send(UMSHARE_IN_BUTTON, u.code, u.value, 0, 0);
			break;
		case UMSDL_WHEEL:
			if (u.x >= -UMSHARE_IN_WHEEL_MAX && u.x <= UMSHARE_IN_WHEEL_MAX && u.y >= -UMSHARE_IN_WHEEL_MAX &&
			    u.y <= UMSHARE_IN_WHEEL_MAX)
				win_send(UMSHARE_IN_WHEEL, 0, 0, u.x, u.y);
			break;
		case UMSDL_FOCUS_LOST:
			win_send(UMSHARE_IN_RELEASE_ALL, 0, 0, 0, 0);
			break;
		case UMSDL_CLOSE:
			return 1;
		case UMSDL_REDRAW:
			redraw = 1;
			break;
		default:
			break;
		}
	}
	if (redraw && WN.tex)
		win_draw();
	return 0;
}

/* --events FILE: the lines as SDL events, queued behind whatever SDL has (test aid; same path as real events) */
static int win_script(const char *path)
{
	FILE *fp = fopen(path, "r");
	if (!fp) {
		perror("umview: --events");
		return -1;
	}
	char line[128];
	int n = 0, rc = 0;
	while (fgets(line, sizeof(line), fp)) {
		SDL_Event_ e;
		memset(&e, 0, sizeof(e));
		int a = 0, b = 0;
		char w[16] = "";
		if (sscanf(line, "%15s %d %d", w, &a, &b) < 1 || w[0] == '#')
			continue;
		if (!strcmp(w, "key")) {
			e.type = b ? SDL_KEYDOWN : SDL_KEYUP;
			e.key.state = (uint8_t)(b != 0);
			e.key.scancode = a;
		} else if (!strcmp(w, "motion")) {
			e.type = SDL_MOUSEMOTION;
			e.motion.x = a;
			e.motion.y = b;
		} else if (!strcmp(w, "button")) {
			e.type = b ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
			e.button.button = (uint8_t)a;
			e.button.state = (uint8_t)(b != 0);
		} else if (!strcmp(w, "wheel")) {
			e.type = SDL_MOUSEWHEEL;
			e.wheel.x = a;
			e.wheel.y = b;
		} else if (!strcmp(w, "focuslost")) {
			e.type = SDL_WINDOWEVENT;
			e.window.event = SDL_WINDOWEVENT_FOCUS_LOST;
		} else if (!strcmp(w, "close")) {
			e.type = SDL_WINDOWEVENT;
			e.window.event = SDL_WINDOWEVENT_CLOSE;
		} else {
			fprintf(stderr, "umview: --events: unknown line: %s", line);
			rc = -1;
			break;
		}
		if (WN.sdl.PushEvent(&e) != 1) {
			fprintf(stderr, "umview: --events: SDL_PushEvent: %s\n", WN.sdl.GetError());
			rc = -1;
			break;
		}
		n++;
	}
	fclose(fp);
	if (!rc)
		fprintf(stderr, "umview: --events: %d events queued\n", n);
	return rc;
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
	int use_vk = 0, use_win = 0, verify = 0, quiet = 0;
	long frames = -1;
	const char *path = NULL, *events = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--vk")) use_vk = 1, use_win = 0;
		else if (!strcmp(argv[i], "--check")) use_vk = 0, use_win = 0;
		else if (!strcmp(argv[i], "--window")) use_win = 1, use_vk = 0;
		else if (!strcmp(argv[i], "--verify")) verify = 1;
		else if (!strcmp(argv[i], "--quiet")) quiet = 1;
		else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atol(argv[++i]);
		else if (!strcmp(argv[i], "--events") && i + 1 < argc) events = argv[++i];
		else path = argv[i];
	}
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	if (!path || strlen(path) >= sizeof(sa.sun_path) || (events && !use_win)) {
		fprintf(stderr, "usage: umview [--vk|--check|--window] [--verify] [--events FILE] [--frames N] [--quiet] "
		        "SOCKET\n");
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
	if (use_win && win_init(s, &hl))
		return 1;
	fprintf(stderr, "umview: connected; guest RAM %llu MiB mapped read-only at %p (fd %s), display shm at +%#llx; %s%s\n",
	        (unsigned long long)(hl.fd_size >> 20), (void *)base, hl.flags & UMSHARE_HELLO_RW ? "rw" : "ro",
	        (unsigned long long)hl.shm_off,
	        use_vk ? "Vulkan host-pointer import on " : use_win ? "SDL window" : "CPU check", use_vk ? V.name : "");
	uint64_t n = 0, sum_bytes = 0, sum_cpu = 0, sum_lat = 0, max_lat = 0, sum_px = 0;
	int rc = 0, vbad = 0, closed = 0, gone = 0, scripted = 0;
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
		if (use_win) {   /* the window's events while waiting for the next frame */
			struct pollfd pf = { .fd = s, .events = POLLIN };
			for (;;) {
				if (win_pump()) {
					closed = 1;
					break;
				}
				int pr = poll(&pf, 1, 8);
				if (pr > 0 || (pr < 0 && errno != EINTR))
					break;
			}
			if (closed)
				break;
		}
		ssize_t r = recv(s, &msg, sizeof(msg), 0);
		struct umshare_frame f = msg.f;
		if (r < (ssize_t)sizeof(f) || f.type != UMSHARE_FRAME || f.nsegs > UMSHARE_MAX_SEGS ||
		    r != (ssize_t)(sizeof(f) + (size_t)f.nsegs * sizeof(struct umshare_seg))) {
			gone = 1;
			break;
		}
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
		} else if (use_win) {
			vbad = 0;
			bytes = win_frame(base, hl.fd_size, fb, hv.fd_size, &f, verify, &vbad);
			if (bytes < 0) {
				rc = 1;
				break;
			}
			nbad += (uint64_t)vbad;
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
			       f.cursor_enable ? " cursor" : "", use_vk || use_win ? "" : (h ? " (checksummed)" : ""));
		if (use_win && events && !scripted) {
			scripted = 1;
			if (win_script(events)) {
				rc = 1;
				break;
			}
		}
	}
	if (use_win) {
		/* what is still queued (a test's last events) goes out before the connection closes */
		if (!closed && !gone && win_pump())
			closed = 1;
		fprintf(stderr, "umview: %s; %llu input events sent%s; the guest goes on\n",
		        closed ? "window closed" : gone ? "xnu-um closed the connection" : "done",
		        (unsigned long long)WN.inputs, WN.ninputs_dropped ? " (some could not be sent)" : "");
		win_close();
	}
	if (verify) {
		printf("umview: verify: %s (%llu transient mismatching frames)\n", vbad ? "LAST FRAME MISMATCHES" : "last frame matches guest memory",
		       (unsigned long long)nbad);
		if (vbad)
			rc = 2;
	}
	if (n)
		printf("umview: %llu frames; per frame: damage %llu px, %s %llu B, viewer cpu %llu us, vblank->done avg %llu us max %llu us; "
		       "%s\n", (unsigned long long)n, (unsigned long long)(sum_px / n),
		       use_vk ? "GPU DMA" : use_win ? "texture upload" : "read in place", (unsigned long long)(sum_bytes / n),
		       (unsigned long long)(sum_cpu / n / 1000), (unsigned long long)(sum_lat / n / 1000),
		       (unsigned long long)(max_lat / 1000),
		       use_win ? "uploaded from the mapping, damaged rectangles only" : "CPU copies by viewer: 0 B");
	if (nsegframes)
		printf("umview: %llu frames from segment lists (v2), %llu views built\n", (unsigned long long)nsegframes,
		       (unsigned long long)nviews);
	fflush(stdout);
	return rc;
}
