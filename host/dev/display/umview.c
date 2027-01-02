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
 *             is drawn over it, and the frame is ACKed as soon as it is in the texture, before the present (which
 *             does not wait for the screen's refresh). A frame with a newer one already waiting is only ACKed; its
 *             damage is uploaded with the newer one, so the window always shows the newest picture. Keys, the
 *             pointer, buttons and the wheel go back to the guest (INPUT messages) when xnu-um takes them; losing the
 *             focus releases everything. While it does, the pointer plane is drawn at this window's own pointer (less
 *             its hot spot) at once, not where the guest's last frame had it. Closing the window ends this viewer
 *             only; the guest goes on, and a new umview can connect. At the end it prints the time from an input
 *             event to the first frame that changed the picture (p50/p90/p99/max).
 *   --events FILE  with --window, test aid and measurement: after the first frame, feed the window these SDL events,
 *             one per line, each at its time: key USAGE 0|1, motion X Y, button SDLBUTTON 0|1, wheel X Y, focuslost,
 *             close; wait MS (the following lines come MS later); drag X0 Y0 X1 Y1 N MS (left button down at X0 Y0,
 *             N moves MS apart to X1 Y1, up); keys USAGE N MS (N presses MS apart).
 *   --lag X,Y  with --window, measurement: 2 s after the first frame, drag the window whose title bar is at X,Y
 *             (screen pixels) 300 x 200 pixels away and back at a constant speed (3 s each way, 60 moves a second),
 *             then press the right and left arrow keys 20 times in it, and print one line: the lag of the picture as
 *             presented (the window's place found in each presented frame, against the time the pointer was sent
 *             there; p50/p90/p99/max), window places per second, the longest stand-still, and key press -> the next
 *             presented change. The window's own mouse and keys are ignored meanwhile; umview ends after it. First a
 *             12 px drag tests that what is at X,Y is a window that follows; otherwise it stops with that line and
 *             exit status 1.
 *   --lag-box L,T,R,B  with --lag: the window's box (screen pixels, edges included). The drag then goes toward
 *             where the window has room, at most 300 x 200 pixels, and keeps the window 32 pixels inside the screen:
 *             macOS holds a window at the screen's edge, and a held window no longer follows the pointer.
 *   --lag-save DIR  with --lag: also write the picture before and after that test and the first two frames where
 *             the window was not found, as DIR/lag-*.ppm.
 *   --frames N  exit after N frames.  --quiet  no per-frame lines.
 *
 * A frame names the fd its pixels and its pointer image are in (px_fd, cursor_fd); with pic=1 the first fd is the
 * device's memory BAR (a scanout there is shown in place) and the second the picture memory (presented frames).
 * Every frame is ACKed with its completion time, so xnu-um logs vblank -> done latency.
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
	uint32_t cw, ch, cgen, hx, hy;
	int cur_loaded;
	/* our own pointer over the window, in screen pixels: the pointer plane is drawn there at once (its hot spot on
	   it), not where the guest's last frame had it */
	int have_ptr;
	int32_t px, py;
	/* input -> the first frame that changed after it: the time of the first input sent since the last such frame */
	uint64_t in_ns;
	uint64_t *in_lat;
	uint32_t in_n, in_cap;
	int intime;                  /* xnu-um takes INPUT with its send time (UMSHARE_HELLO_INTIME) */
	int shown;                   /* xnu-um takes SHOWN after each present (UMSHARE_HELLO_SHOWN) */
	/* --events: the script's events and when each is due */
	struct scr_ev { uint64_t at_ms; SDL_Event_ e; } *scr;
	uint32_t scr_n, scr_cap, scr_i;
	uint64_t scr_t0;
} WN;

/* --lag X,Y (measurement): the picture's lag as presented. The window whose title bar is at X,Y (screen pixels) is
   dragged at a constant speed, LAG_MOVES moves LAG_STEP_NS apart (3 s), there and back; then LAG_KEYS arrow keys are
   pressed in it (right, right, then left and right in turn, so that a selection moves at each press). The drag is
   LAG_DX x LAG_DY pixels toward where the pointer has room. With --lag-box, the window's box, it goes toward where
   the window has room, at most that far, and keeps the box LAG_EDGE pixels inside the screen: macOS holds a window
   at the screen's edge, and a held window no longer follows the pointer. First a test: with the button down the
   pointer moves LAG_NUDGE pixels right. macOS may move the window a pixel less at the first move of a drag, so the
   window's move is found among LAG_NUDGE +- LAG_SLIP: the points of an area around and below the grab point
   that moved by it, exactly, and differ from the pixel that far right of them (an edge), are the window's points;
   the move that gives the most of them is taken. Fewer than LAG_MINPTS: nothing there follows a drag (no window, or
   an icon, whose drag image is translucent), and the run stops with that line. The pointer's own place is left out
   of the area. After the test the window keeps the same offset from the pointer, so each leg compares the moves
   sent from its start. For each
   presented frame with new pixels the window's place is then found in what was presented (its points, taken before
   each leg, compared at each place the pointer was sent to): lag = the time the present call returned minus the
   time the pointer was sent to that place. A key: the time to the first presented frame with new pixels (within
   1 s). The monitor's own delay is not in it. */
#define LAG_MOVES   180
#define LAG_STEP_NS 16666667ull
#define LAG_KEYS    20
#define LAG_AW      320                 /* the area the window's points come from: around and below the grab point */
#define LAG_AH      192
#define LAG_AY      16                  /* of it, above the grab point */
#define LAG_SUB     4                   /* every 4th pixel of it, both ways */
#define LAG_NA      ((LAG_AW / LAG_SUB) * (LAG_AH / LAG_SUB))
#define LAG_NUDGE   12
#define LAG_SLIP    3                   /* the window's move at the test may be this much more or less */
#define LAG_MINPTS  48
#define LAG_DX      300                 /* the drag, at most */
#define LAG_DY      200
#define LAG_EDGE    32                  /* with --lag-box: the window's box stays this far inside the screen */
#define LAG_MINDRAG 60                  /* with --lag-box: a shorter drag is no test */
#define LAG_KEY_RIGHT 0x4f              /* HID keyboard usages */
#define LAG_KEY_LEFT  0x50
#define LAG_CUR0    (-8)                /* the pointer's box, from the grab point: left out (a drawn pointer, a drag */
#define LAG_CUR1    40                  /* image next to it) */
#define LAG_MAXS    8192
#define LAG_NSAVE   2                   /* --lag-save: frames where the window was not found, kept as pictures */
_Static_assert(LAG_NUDGE > LAG_SLIP && LAG_AW % LAG_SUB == 0, "the nudge moves the window right");
enum { LAG_MOVE, LAG_BUTTON, LAG_PROBE, LAG_CHECK, LAG_MARK, LAG_END, LAG_KEY, LAG_DONE };
static struct {
	int on, started, done, failed;
	int32_t x0, y0;                     /* the grab point */
	int box_on;                         /* --lag-box L,T,R,B given: the window's box, edges included */
	int32_t box[4];
	int32_t slip;                       /* the window's move at the test, less LAG_NUDGE */
	const char *save;                   /* --lag-save DIR, or NULL */
	uint32_t nsaved;
	struct lag_op { uint64_t at; uint32_t op, code, value; int32_t x, y; } *op;
	uint32_t nop, iop;
	uint32_t *shadow;                   /* the presented picture (the texture's pixels), sw x sh */
	uint32_t sw, sh;
	int32_t cx, cy;                     /* where the pointer was sent last */
	/* the drag going on (seg >= 0): the places the pointer was sent to, path[0] the grab point */
	int seg, state;                     /* state 0: the window not moved yet, 1 moving, 2 arrived */
	struct { uint64_t t; int32_t x, y; } path[LAG_MOVES + 1];
	uint32_t npath;
	uint32_t *before;                   /* the picture before the nudge (LAG_PROBE), sw x sh */
	int32_t bx, by;                     /* the area's top-left on the screen */
	struct { int16_t x, y; } pt[LAG_NA]; /* the window's points, from the grab point */
	uint32_t ref[LAG_NA];               /* their pixels at the start of the leg */
	uint32_t npt, narea;
	uint32_t last_k;
	uint64_t first_t, last_change, still_max, move_ns;
	uint32_t positions, arrived, unmatched, ambiguous;
	uint64_t lag[LAG_MAXS];
	uint32_t nlag;
	/* keys */
	uint64_t key_t, klag[LAG_KEYS];
	uint32_t nk, kpress, knone;
	/* the tool's own cost: the copy (before the present, so inside the lag) and the search (after it) */
	uint64_t copy_ns, copy_max, ncopy, find_ns, find_max, nframes;
} LG = { .seg = -1 };

static int win_init(int sock, const struct umshare_hello *hl)
{
	if (umsdl_load(&WN.sdl, 1)) {
		fprintf(stderr, "umview: --window needs SDL2 (libSDL2-2.0.so.0), which was not found\n");
		return -1;
	}
	WN.sdl.SetHint("SDL_RENDER_SCALE_QUALITY", "linear");
	WN.sdl.SetHint("SDL_RENDER_VSYNC", "0");   /* a present does not wait for the screen's refresh (the environment
	                                              may still say otherwise: SDL_RENDER_VSYNC=1) */
	if (WN.sdl.Init(SDL_INIT_VIDEO) != 0) {
		fprintf(stderr, "umview: SDL video: %s\n", WN.sdl.GetError());
		return -1;
	}
	WN.sock = sock;
	WN.input = (hl->flags & UMSHARE_HELLO_INPUT) != 0;
	WN.intime = (hl->flags & UMSHARE_HELLO_INTIME) != 0;
	WN.shown = (hl->flags & UMSHARE_HELLO_SHOWN) != 0;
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
	free(WN.scr);
	WN.scr = NULL;
	free(LG.shadow);
	LG.shadow = NULL;
	free(LG.before);
	LG.before = NULL;
	free(LG.op);
	LG.op = NULL;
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
	if (LG.on) {   /* --lag: the presented picture kept beside the texture, black as it */
		free(LG.shadow);
		free(LG.before);            /* a picture of the old size is no reference */
		LG.before = NULL;
		LG.shadow = calloc((size_t)w * h, 4);
		LG.sw = LG.shadow ? w : 0;
		LG.sh = LG.shadow ? h : 0;
	}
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
		const int32_t x = WN.have_ptr ? WN.px - (int32_t)WN.hx : WN.cx;
		const int32_t y = WN.have_ptr ? WN.py - (int32_t)WN.hy : WN.cy;
		SDL_Rect_ src = { 0, 0, (int)WN.cw, (int)WN.ch }, dst = { x, y, (int)WN.cw, (int)WN.ch };
		WN.sdl.RenderCopy(WN.ren, WN.ctex, &src, &dst);
	}
	WN.sdl.RenderPresent(WN.ren);
}

/* after a frame's present: SHOWN with the time the present call returned (the window system has the picture; SDL2
   gives no time of light on the glass) and the screen's refresh period if SDL knows it */
static void win_shown(uint64_t seq, uint64_t present_ns)
{
	SDL_DisplayMode_ m = { 0 };
	uint64_t period = 0;
	if (WN.sdl.GetWindowDisplayMode && WN.win && WN.sdl.GetWindowDisplayMode(WN.win, &m) == 0 && m.refresh_rate > 0)
		period = 1000000000ull / (uint64_t)m.refresh_rate;
	struct umshare_shown sh = { .type = UMSHARE_SHOWN, .seq = seq, .present_ns = present_ns, .period_ns = period };
	send(WN.sock, &sh, sizeof(sh), MSG_NOSIGNAL);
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

/* one frame: upload the damaged rectangles (all of the plane into a fresh texture, or with all) from the mapping; the
   caller presents (win_draw). After this the frame's pixels are in the texture: the mapping is not read again.
   fb/fb_size: where the pixels are (all of guest RAM, a segment view, or the fd px_fd names); base/size: the fd the
   pointer image is in. Returns the bytes uploaded, -1 if there is no window. */
static int64_t win_frame(const uint8_t *base, uint64_t size, const uint8_t *fb, uint64_t fb_size,
                         const struct umshare_frame *f, int all, int verify, int *vbad)
{
	int fresh = win_target(f->width, f->height);
	if (fresh < 0)
		return -1;
	fresh |= all;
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
		const uint64_t lc0 = LG.shadow ? mono_ns(CLOCK_MONOTONIC) : 0;
		uint64_t lcopy = 0;                   /* --lag: time in the copy */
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
			const uint8_t *src = fb + f->px_off + (uint64_t)r.y0 * f->stride + (uint64_t)r.x0 * 4;
			int pitch = (int)f->stride;
			if (LG.shadow && LG.sw == WN.tw && LG.sh == WN.th) {   /* --lag: the pixels go through the copy */
				const uint64_t c0 = mono_ns(CLOCK_MONOTONIC);
				uint32_t *dst = LG.shadow + (size_t)d.y * LG.sw + (uint32_t)d.x;
				for (int yy = 0; yy < d.h; yy++)
					memcpy(dst + (size_t)yy * LG.sw, src + (uint64_t)yy * f->stride, (size_t)d.w * 4);
				src = (const uint8_t *)dst;
				pitch = (int)(LG.sw * 4);
				lcopy += mono_ns(CLOCK_MONOTONIC) - c0;
			}
			WN.sdl.UpdateTexture(WN.tex, &d, src, pitch);
			bytes += (int64_t)d.w * d.h * 4;
		}
		if (lc0) {
			LG.copy_ns += lcopy;
			LG.copy_max = lcopy > LG.copy_max ? lcopy : LG.copy_max;
			LG.ncopy++;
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
		WN.hx = f->cursor_hot_x < f->cursor_w ? f->cursor_hot_x : 0;
		WN.hy = f->cursor_hot_y < f->cursor_h ? f->cursor_hot_y : 0;
	}
	if (verify && px_ok)
		*vbad = win_verify(fb, f) != 0;
	return bytes;
}

static void win_send(uint32_t kind, uint32_t code, int32_t value, int32_t x, int32_t y)
{
	if (!WN.input)
		return;
	struct umshare_input_t m = { .in = { .type = UMSHARE_INPUT, .kind = kind, .code = code, .value = value, .x = x,
	                                     .y = y }, .send_ns = mono_ns(CLOCK_MONOTONIC) };
	const size_t len = WN.intime ? sizeof(m) : sizeof(m.in);   /* with the send time where xnu-um takes it */
	if (send(WN.sock, &m, len, MSG_NOSIGNAL) == (ssize_t)len) {
		WN.inputs++;
		if (!WN.in_ns)
			WN.in_ns = m.send_ns;
		if (LG.on && kind == UMSHARE_IN_POINTER) {   /* --lag: the drag's path, as sent */
			LG.cx = x;
			LG.cy = y;
			if (LG.seg >= 0 && LG.npath && LG.npath <= LAG_MOVES) {
				LG.path[LG.npath].t = m.send_ns;
				LG.path[LG.npath].x = x;
				LG.path[LG.npath].y = y;
				LG.npath++;
			}
		}
		if (LG.on && kind == UMSHARE_IN_KEY && value == 1) {   /* --lag: a key press waits for its answer */
			LG.knone += LG.key_t != 0;
			LG.key_t = m.send_ns;
			LG.kpress++;
		}
	} else {
		WN.ninputs_dropped++;
	}
}

/* a frame that changed the picture was shown at t: the time since the first input before it is one sample */
static void win_in_sample(uint64_t t)
{
	if (!WN.in_ns)
		return;
	if (WN.in_n == WN.in_cap) {
		uint32_t nc = WN.in_cap ? WN.in_cap * 2 : 1024;
		uint64_t *p = nc <= 1u << 20 ? realloc(WN.in_lat, (size_t)nc * sizeof(*p)) : NULL;
		if (!p) {
			WN.in_ns = 0;
			return;
		}
		WN.in_lat = p;
		WN.in_cap = nc;
	}
	WN.in_lat[WN.in_n++] = t > WN.in_ns ? t - WN.in_ns : 0;
	WN.in_ns = 0;
}

static int cmp_u64(const void *a, const void *b)
{
	const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

/* --lag: one step of the run at at_ns */
static int lag_add(uint64_t at, uint32_t op, uint32_t code, uint32_t value, int32_t x, int32_t y)
{
	if (LG.nop % 256 == 0) {
		void *p = realloc(LG.op, ((size_t)LG.nop + 256) * sizeof(*LG.op));
		if (!p)
			return -1;
		LG.op = p;
	}
	LG.op[LG.nop++] = (struct lag_op){ at, op, code, value, x, y };
	return 0;
}

/* --lag: the run, from t0 on: to the grab point, button down, the drag there and back, button up, the keys */
static int lag_start(uint64_t t0)
{
	LG.started = 1;
	const int32_t w = (int32_t)LG.sw, h = (int32_t)LG.sh;
	if (!LG.shadow || LG.x0 < 0 || LG.y0 < 0 || LG.x0 >= w || LG.y0 >= h) {
		fprintf(stderr, "umview: --lag %d,%d: %s\n", LG.x0, LG.y0, LG.shadow ? "not on the screen" : "no memory");
		return -1;
	}
	int32_t dx, dy;
	if (LG.box_on) {
		/* toward where the window's box has more room, keeping it LAG_EDGE inside the screen */
		const int32_t *b = LG.box;
		if (b[0] < 0 || b[1] < 0 || b[2] >= w || b[3] >= h || b[0] >= b[2] || b[1] >= b[3] || LG.x0 < b[0] ||
		    LG.x0 > b[2] || LG.y0 < b[1] || LG.y0 > b[3]) {
			fprintf(stderr, "umview: --lag %d,%d: the box %d,%d,%d,%d is not on the %dx%d screen around that point\n",
			        LG.x0, LG.y0, b[0], b[1], b[2], b[3], w, h);
			return -1;
		}
		const int32_t r = w - 1 - LAG_EDGE - b[2], l = b[0] - LAG_EDGE, d = h - 1 - LAG_EDGE - b[3],
		              u = b[1] - LAG_EDGE;
		dx = r >= l ? (r > LAG_DX ? LAG_DX : r > 0 ? r : 0) : -(l > LAG_DX ? LAG_DX : l > 0 ? l : 0);
		dy = d >= u ? (d > LAG_DY ? LAG_DY : d > 0 ? d : 0) : -(u > LAG_DY ? LAG_DY : u > 0 ? u : 0);
		if (abs(dx) < LAG_MINDRAG && abs(dy) < LAG_MINDRAG) {   /* shorter: several moves share each place */
			fprintf(stderr, "umview: --lag %d,%d: the window %d,%d,%d,%d has no room for a drag of %d pixels that "
			        "keeps it %d pixels inside the %dx%d screen\n", LG.x0, LG.y0, b[0], b[1], b[2], b[3], LAG_MINDRAG,
			        LAG_EDGE, w, h);
			return -1;
		}
	} else {
		/* toward where the pointer stays on the screen (the display takes a negative place as a malformed message
		   and ends the viewer); window points off the screen are left out of the search */
		dx = LG.x0 + LAG_DX < w ? LAG_DX : -LAG_DX;
		dy = LG.y0 + LAG_DY < h ? LAG_DY : -LAG_DY;
		if (LG.x0 + dx < 0 || LG.y0 + dy < 0) {
			fprintf(stderr, "umview: --lag %d,%d: no room for a drag of %d x %d pixels on a %dx%d screen\n", LG.x0,
			        LG.y0, LAG_DX, LAG_DY, w, h);
			return -1;
		}
	}
	uint64_t t = t0;
	int rc = lag_add(t, LAG_MOVE, 0, 0, LG.x0, LG.y0);
	t += 200000000ull;
	rc |= lag_add(t, LAG_BUTTON, 0, 1, 0, 0);
	t += 600000000ull;                        /* the window comes to the front meanwhile */
	rc |= lag_add(t, LAG_PROBE, 0, 0, 0, 0);  /* the test: does what is there follow a nudge? */
	rc |= lag_add(t, LAG_MOVE, 0, 0, LG.x0 + LAG_NUDGE, LG.y0);
	t += 500000000ull;
	rc |= lag_add(t, LAG_CHECK, 0, 0, 0, 0);
	rc |= lag_add(t, LAG_MOVE, 0, 0, LG.x0, LG.y0);
	t += 400000000ull;
	for (int leg = 0; leg < 2; leg++) {
		const int32_t ax = leg ? LG.x0 + dx : LG.x0, ay = leg ? LG.y0 + dy : LG.y0;
		const int32_t bx = leg ? LG.x0 : LG.x0 + dx, by = leg ? LG.y0 : LG.y0 + dy;
		rc |= lag_add(t, LAG_MARK, (uint32_t)leg, 0, 0, 0);
		for (int k = 1; k <= LAG_MOVES; k++)
			rc |= lag_add(t + (uint64_t)k * LAG_STEP_NS, LAG_MOVE, 0, 0, ax + (bx - ax) * k / LAG_MOVES,
			              ay + (by - ay) * k / LAG_MOVES);
		t += (uint64_t)LAG_MOVES * LAG_STEP_NS + 1000000000ull;
		rc |= lag_add(t, LAG_END, (uint32_t)leg, 0, 0, 0);
	}
	rc |= lag_add(t, LAG_BUTTON, 0, 0, 0, 0);
	t += 500000000ull;
	for (int k = 0; k < LAG_KEYS; k++, t += 400000000ull) {   /* right, right, then left and right in turn */
		const uint32_t key = k < 2 || k % 2 ? LAG_KEY_RIGHT : LAG_KEY_LEFT;
		rc |= lag_add(t, LAG_KEY, key, 1, 0, 0);
		rc |= lag_add(t + 60000000ull, LAG_KEY, key, 0, 0, 0);
	}
	t += 1000000000ull;
	rc |= lag_add(t, LAG_DONE, 0, 0, 0, 0);
	if (rc)
		return -1;
	fprintf(stderr, "umview: --lag: dragging the window at %d,%d by %+d,%+d and back (%d moves of %.1f ms each way%s), "
	        "then %d arrow key presses; hands off the window for %.1f s\n", LG.x0, LG.y0, dx, dy, LAG_MOVES,
	        (double)LAG_STEP_NS / 1e6, LG.box_on ? ", the window's box kept inside the screen" : "", LAG_KEYS,
	        (double)(t - t0) / 1e9);
	return 0;
}

/* the presented pixel at x, y (no alpha), or ~0u off the screen */
static uint32_t lag_px(int32_t x, int32_t y)
{
	if (x < 0 || y < 0 || x >= (int32_t)LG.sw || y >= (int32_t)LG.sh)
		return ~0u;
	return LG.shadow[(size_t)y * LG.sw + (uint32_t)x] & 0xffffffu;
}

/* --lag-save: the presented picture as a binary PPM, DIR/lag-NAME.ppm */
static void lag_save(const char *name)
{
	if (!LG.save || !LG.shadow)
		return;
	char p[4096];
	snprintf(p, sizeof(p), "%s/lag-%s.ppm", LG.save, name);
	FILE *f = fopen(p, "wb");
	uint8_t *row = malloc((size_t)LG.sw * 3);
	if (f && row) {
		fprintf(f, "P6\n%u %u\n255\n", LG.sw, LG.sh);
		for (uint32_t y = 0; y < LG.sh; y++) {
			for (uint32_t x = 0; x < LG.sw; x++) {
				const uint32_t v = LG.shadow[(size_t)y * LG.sw + x];
				row[x * 3] = (uint8_t)(v >> 16);
				row[x * 3 + 1] = (uint8_t)(v >> 8);
				row[x * 3 + 2] = (uint8_t)v;
			}
			fwrite(row, 3, LG.sw, f);
		}
	}
	free(row);
	if (f)
		fclose(f);
	fprintf(stderr, "umview: --lag: saved %s\n", p);
}

/* mismatching window points moved by dx, dy in the presented picture; -1: less than half of them on the screen */
static int lag_diff(int32_t dx, int32_t dy)
{
	int bad = 0;
	uint32_t on = 0;
	for (uint32_t i = 0; i < LG.npt; i++) {
		const uint32_t v = lag_px(LG.path[0].x + LG.pt[i].x + dx, LG.path[0].y + LG.pt[i].y + dy);
		if (v == ~0u)
			continue;
		on++;
		bad += v != LG.ref[i];
	}
	return on * 2 < LG.npt ? -1 : bad;
}

/* the nudge's start: the picture as presented now */
static void lag_probe(void)
{
	LG.bx = LG.x0 - LAG_AW / 2;
	LG.by = LG.y0 - LAG_AY;
	free(LG.before);
	LG.before = malloc((size_t)LG.sw * LG.sh * 4);
	if (LG.before)
		memcpy(LG.before, LG.shadow, (size_t)LG.sw * LG.sh * 4);
	lag_save("before");
}

/* the pixel at x, y before the nudge (no alpha), or ~0u off the screen */
static uint32_t lag_before(int32_t x, int32_t y)
{
	if (x < 0 || y < 0 || x >= (int32_t)LG.sw || y >= (int32_t)LG.sh)
		return ~0u;
	return LG.before[(size_t)y * LG.sw + (uint32_t)x] & 0xffffffu;
}

/* the area's points that moved right by s exactly and differ from the pixel s right of them before (an even colour
   matches anywhere); with keep, they become the window's points */
static uint32_t lag_moved(int32_t s, int keep)
{
	uint32_t n = 0;
	if (keep)
		LG.narea = 0;
	for (int32_t y = 0; y < LAG_AH; y += LAG_SUB)
		for (int32_t x = 0; x < LAG_AW; x += LAG_SUB) {
			const int32_t rx = LG.bx + x - LG.x0, ry = LG.by + y - LG.y0;   /* from the grab point */
			const uint32_t b = lag_before(LG.bx + x, LG.by + y);
			if (b == ~0u || (rx >= LAG_CUR0 && rx < LAG_CUR1 + LAG_NUDGE + LAG_SLIP && ry >= LAG_CUR0 &&
			                 ry < LAG_CUR1))
				continue;                        /* off the screen, or the pointer's box */
			LG.narea += (uint32_t)keep;
			const uint32_t right = x + s < LAG_AW ? lag_before(LG.bx + x + s, LG.by + y) : ~0u;
			if (right == ~0u || right == b || lag_px(LG.bx + x + s, LG.by + y) != b)
				continue;
			if (keep) {
				LG.pt[n].x = (int16_t)rx;
				LG.pt[n].y = (int16_t)ry;
			}
			n++;
		}
	return n;
}

/* the nudge's end: the window's move is the one within LAG_NUDGE +- LAG_SLIP that most points of the area made; its
   points are the window's. 0, or -1: not enough of them */
static int lag_check(void)
{
	lag_save("nudged");
	LG.npt = LG.narea = 0;
	if (!LG.before)
		return -1;
	uint32_t best = 0;
	int32_t s = LAG_NUDGE;
	for (int32_t d = 0; d <= LAG_SLIP; d++)   /* the nudge itself first: a tie keeps the move nearer to it */
		for (int32_t sign = 1; sign >= (d ? -1 : 1); sign -= 2) {
			const uint32_t n = lag_moved(LAG_NUDGE + sign * d, 0);
			if (n > best) {
				best = n;
				s = LAG_NUDGE + sign * d;
			}
		}
	LG.slip = s - LAG_NUDGE;
	LG.npt = lag_moved(s, 1);
	return LG.npt >= LAG_MINPTS ? 0 : -1;
}

/* the drag's start: the grab point and the window's points, from the presented picture */
static void lag_mark(int seg)
{
	LG.seg = seg;
	LG.state = 0;
	LG.path[0].t = mono_ns(CLOCK_MONOTONIC);
	LG.path[0].x = LG.cx;
	LG.path[0].y = LG.cy;
	LG.npath = 1;
	LG.last_k = 0;
	for (uint32_t i = 0; i < LG.npt; i++)
		LG.ref[i] = lag_px(LG.cx + LG.pt[i].x, LG.cy + LG.pt[i].y);
}

/* --lag: a frame with new pixels was presented at t */
static void lag_find(uint64_t t)
{
	if (LG.key_t) {                           /* the answer to a key press */
		if (t - LG.key_t <= 1000000000ull && LG.nk < LAG_KEYS)
			LG.klag[LG.nk++] = t - LG.key_t;
		else
			LG.knone++;
		LG.key_t = 0;
	}
	if (LG.seg < 0 || LG.state == 2 || LG.npath < 2)
		return;
	int best = -1;
	uint32_t kmin = 0, kmax = 0;
	for (uint32_t k = 0; k < LG.npath; k++) {
		const int dd = lag_diff(LG.path[k].x - LG.path[0].x, LG.path[k].y - LG.path[0].y);
		if (dd < 0)
			continue;
		if (best < 0 || dd < best) {
			best = dd;
			kmin = kmax = k;
		} else if (dd == best) {
			kmax = k;
		}
	}
	if (best < 0 || best > (int)(LG.npt / 10)) {   /* not there: drawn half (torn), or covered */
		LG.unmatched++;
		if (LG.nsaved < LAG_NSAVE) {
			char nm[32];
			snprintf(nm, sizeof(nm), "miss-%u", ++LG.nsaved);
			lag_save(nm);
		}
		return;
	}
	if (kmax - kmin > 3) {                    /* the patch is too even here to tell */
		LG.ambiguous++;
		return;
	}
	const uint32_t k = kmax;
	if (LG.state == 0) {
		if (!k)
			return;                           /* not moved yet */
		LG.state = 1;
		LG.first_t = t;
		LG.last_change = t;
	}
	if (LG.nlag < LAG_MAXS)
		LG.lag[LG.nlag++] = t - LG.path[k].t;
	if (k != LG.last_k) {
		LG.positions++;
		if (t - LG.last_change > LG.still_max)
			LG.still_max = t - LG.last_change;
		LG.last_change = t;
		LG.last_k = k;
	}
	if (k == LAG_MOVES) {                     /* arrived */
		LG.state = 2;
		LG.arrived++;
		LG.move_ns += t - LG.first_t;
	}
}

static void lag_frame(uint64_t t)
{
	if (!LG.on || !LG.shadow)
		return;
	lag_find(t);
	const uint64_t d = mono_ns(CLOCK_MONOTONIC) - t;   /* the search, after the present */
	LG.find_ns += d;
	LG.find_max = d > LG.find_max ? d : LG.find_max;
	LG.nframes++;
}

static double lag_ms(const uint64_t *v, uint32_t n, uint32_t pct)
{
	return n ? (double)v[(uint64_t)(n - 1) * pct / 100] / 1e6 : 0.0;
}

/* --lag: the one summary line (stdout) */
static void lag_report(void)
{
	qsort(LG.lag, LG.nlag, sizeof(*LG.lag), cmp_u64);
	qsort(LG.klag, LG.nk, sizeof(*LG.klag), cmp_u64);
	printf("umview: lag: drag %u frames, lag p50 %.1f p90 %.1f p99 %.1f max %.1f ms (p50 %.1f frames of 16.7 ms), "
	       "%.1f window places/s (pointer 60/s), longest stand-still %.1f ms, %u of 2 drags arrived, %u frames not "
	       "found, %u unclear (%u window points) | keys: %u of %u answered, p50 %.1f p90 %.1f max %.1f ms | "
	       "time of present: "
	       "SDL_RenderPresent returned (the monitor not in it) | this tool per frame: copy avg %.0f max %.0f us "
	       "(before the present: in the lag), search avg %.0f max %.0f us (after it)\n", LG.nlag,
	       lag_ms(LG.lag, LG.nlag, 50), lag_ms(LG.lag, LG.nlag, 90), lag_ms(LG.lag, LG.nlag, 99),
	       lag_ms(LG.lag, LG.nlag, 100), lag_ms(LG.lag, LG.nlag, 50) / 16.667,
	       LG.move_ns ? (double)LG.positions * 1e9 / (double)LG.move_ns : 0.0, (double)LG.still_max / 1e6,
	       LG.arrived, LG.unmatched, LG.ambiguous, LG.npt, LG.nk, LG.kpress, lag_ms(LG.klag, LG.nk, 50),
	       lag_ms(LG.klag, LG.nk, 90), lag_ms(LG.klag, LG.nk, 100),
	       LG.ncopy ? (double)LG.copy_ns / (double)LG.ncopy / 1e3 : 0.0, (double)LG.copy_max / 1e3,
	       LG.nframes ? (double)LG.find_ns / (double)LG.nframes / 1e3 : 0.0, (double)LG.find_max / 1e3);
	fflush(stdout);
}

/* --lag: the steps that are due */
static void lag_tick(void)
{
	if (!LG.on || !LG.started || LG.done)
		return;
	const uint64_t now = mono_ns(CLOCK_MONOTONIC);
	while (LG.iop < LG.nop && now >= LG.op[LG.iop].at) {
		const struct lag_op *o = &LG.op[LG.iop++];
		switch (o->op) {
		case LAG_MOVE:
			win_send(UMSHARE_IN_POINTER, 0, 0, o->x, o->y);
			WN.px = o->x;                     /* our pointer is drawn there */
			WN.py = o->y;
			WN.have_ptr = 1;
			break;
		case LAG_BUTTON:
			win_send(UMSHARE_IN_BUTTON, 0, (int32_t)o->value, 0, 0);
			break;
		case LAG_PROBE:
			lag_probe();
			break;
		case LAG_CHECK:
			if (lag_check()) {                    /* nothing there follows: let go, and stop with the reason */
				win_send(UMSHARE_IN_POINTER, 0, 0, LG.x0, LG.y0);
				win_send(UMSHARE_IN_BUTTON, 0, 0, 0, 0);
				if (!LG.before)
					printf("umview: lag: stopped: no memory for the picture before the %d px drag\n", LAG_NUDGE);
				else
					printf("umview: lag: stopped: nothing at %d,%d follows a %d px drag (%u of %u points of the area "
					       "moved with it, want >= %d): give a point in the title bar of an open window\n", LG.x0,
					       LG.y0, LAG_NUDGE, LG.npt, LG.narea, LAG_MINPTS);
				fflush(stdout);
				LG.failed = 1;
				LG.done = 1;
				return;
			}
			fprintf(stderr, "umview: --lag: the window follows: %u of %u points of the area are its own; it moved %d "
			        "pixels for the %d pixel move\n", LG.npt, LG.narea, LAG_NUDGE + LG.slip, LAG_NUDGE);
			break;
		case LAG_MARK:
			lag_mark((int)o->code);
			break;
		case LAG_END:
			if (LG.state == 1)                    /* not arrived: the moving time up to its last place */
				LG.move_ns += LG.last_change - LG.first_t;
			LG.seg = -1;
			break;
		case LAG_KEY:
			win_send(UMSHARE_IN_KEY, o->code, (int32_t)o->value, 0, 0);
			break;
		default:
			LG.knone += LG.key_t != 0;
			LG.key_t = 0;
			lag_report();
			LG.done = 1;
			return;
		}
	}
}

/* --window: the damage of frames passed over (a newer one was already waiting), as one box, for the next frame shown;
   any change of where the picture is means the next frame is uploaded whole */
static struct {
	int have, whole;
	struct umshare_frame g;   /* the geometry of the last one passed over */
	struct umdisp_rect box;
} CA;

static int same_geom(const struct umshare_frame *a, const struct umshare_frame *b)
{
	return a->width == b->width && a->height == b->height && a->src_w == b->src_w && a->src_h == b->src_h &&
	       a->plane_x == b->plane_x && a->plane_y == b->plane_y && a->px_off == b->px_off && a->stride == b->stride &&
	       a->px_fd == b->px_fd && a->format == b->format;
}

static void carry_add(const struct umshare_frame *f)
{
	if (CA.have && !same_geom(&CA.g, f))
		CA.whole = 1;
	CA.g = *f;
	uint32_t n = f->ndamage < UMSHARE_MAX_DAMAGE ? f->ndamage : UMSHARE_MAX_DAMAGE;
	for (uint32_t i = 0; i < n; i++) {
		const struct umdisp_rect r = f->damage[i];
		if (r.x1 <= r.x0 || r.y1 <= r.y0)
			continue;
		if (!CA.have || CA.box.x1 <= CA.box.x0) {
			CA.box = r;
		} else {
			if (r.x0 < CA.box.x0) CA.box.x0 = r.x0;
			if (r.y0 < CA.box.y0) CA.box.y0 = r.y0;
			if (r.x1 > CA.box.x1) CA.box.x1 = r.x1;
			if (r.y1 > CA.box.y1) CA.box.y1 = r.y1;
		}
		CA.have = 1;
	}
	CA.have = 1;
}

/* the frame about to be shown takes the carried damage: 1 when it must be uploaded whole */
static int carry_take(struct umshare_frame *f)
{
	if (!CA.have)
		return 0;
	int whole = CA.whole || !same_geom(&CA.g, f);
	if (!whole && CA.box.x1 > CA.box.x0 && CA.box.y1 > CA.box.y0) {
		if (f->ndamage < UMSHARE_MAX_DAMAGE)
			f->damage[f->ndamage++] = CA.box;
		else
			whole = 1;
	}
	memset(&CA, 0, sizeof(CA));
	return whole;
}

/* SDL events -> the guest. 1: the window was closed */
static int win_pump(void)
{
	SDL_Event_ e;
	int redraw = 0;
	while (WN.sdl.PollEvent(&e)) {
		struct umsdl_in u;
		int kind = umsdl_event(&e, &u);
		if (LG.started && !LG.done && (kind == UMSDL_KEY || kind == UMSDL_POINTER || kind == UMSDL_BUTTON ||
		                               kind == UMSDL_WHEEL))
			continue;                        /* --lag runs: the window's own input would change the path */
		switch (kind) {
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
			if (WN.input) {            /* the guest follows this pointer: draw its cursor here now */
				WN.px = u.x;
				WN.py = u.y;
				WN.have_ptr = 1;
				redraw = 1;
			}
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

/* one scripted event at ms after the start */
static int script_add(uint64_t at_ms, const SDL_Event_ *e)
{
	if (WN.scr_n == WN.scr_cap) {
		const uint32_t nc = WN.scr_cap ? WN.scr_cap * 2 : 256;
		void *p = nc <= 1u << 20 ? realloc(WN.scr, (size_t)nc * sizeof(*WN.scr)) : NULL;
		if (!p) {
			fprintf(stderr, "umview: --events: too many events\n");
			return -1;
		}
		WN.scr = p;
		WN.scr_cap = nc;
	}
	WN.scr[WN.scr_n].at_ms = at_ms;
	WN.scr[WN.scr_n].e = *e;
	WN.scr_n++;
	return 0;
}

/* --events FILE: the lines as SDL events, each at its time (wait MS moves the time on; test aid and measurement:
   the same path as real events) */
static int win_script(const char *path)
{
	FILE *fp = fopen(path, "r");
	if (!fp) {
		perror("umview: --events");
		return -1;
	}
	char line[128];
	int n = 0, rc = 0;
	uint64_t at = 0;                             /* ms after the script starts */
	while (fgets(line, sizeof(line), fp)) {
		SDL_Event_ e;
		memset(&e, 0, sizeof(e));
		int a = 0, b = 0, c3 = 0, c4 = 0, c5 = 0, c6 = 0;
		char w[16] = "";
		if (sscanf(line, "%15s %d %d %d %d %d %d", w, &a, &b, &c3, &c4, &c5, &c6) < 1 || w[0] == '#')
			continue;
		if (!strcmp(w, "wait")) {
			if (a < 0 || a > 600000) {
				fprintf(stderr, "umview: --events: wait %d: 0..600000 ms\n", a);
				rc = -1;
				break;
			}
			at += (uint64_t)a;
			continue;
		}
		if (!strcmp(w, "drag") || !strcmp(w, "keys")) {
			/* drag X0 Y0 X1 Y1 N MS: left button down at X0 Y0, N moves MS apart to X1 Y1, up.
			   keys SCANCODE N MS: N presses MS apart (up half way) */
			const int drag = w[0] == 'd', steps = drag ? c5 : b, ms = drag ? c6 : c3;
			if (steps < 1 || steps > 10000 || ms < 1 || ms > 10000 || (!drag && (a < 4 || a > 231))) {
				fprintf(stderr, "umview: --events: bad %s line: %s", w, line);
				rc = -1;
				break;
			}
			for (int i = 0; i <= steps + 1 && !rc; i++) {
				SDL_Event_ g, u;
				memset(&g, 0, sizeof(g));
				memset(&u, 0, sizeof(u));
				if (drag) {
					g.type = SDL_MOUSEMOTION;
					const int k = i < steps ? i : steps;
					g.motion.x = a + (c3 - a) * k / steps;
					g.motion.y = b + (c4 - b) * k / steps;
					if (i == 0 || i == steps + 1) {       /* down at the start, up at the end */
						u.type = i ? SDL_MOUSEBUTTONUP : SDL_MOUSEBUTTONDOWN;
						u.button.button = 1;
						u.button.state = (uint8_t)(i == 0);
					}
					rc = script_add(at, &g) || (u.type && script_add(at, &u));
					at += (uint64_t)ms;
				} else if (i < steps) {
					g.type = SDL_KEYDOWN;
					g.key.state = 1;
					g.key.scancode = a;
					u.type = SDL_KEYUP;
					u.key.scancode = a;
					rc = script_add(at, &g) || script_add(at + (uint64_t)ms / 2, &u);
					at += (uint64_t)ms;
				}
				n += drag ? 1 + (u.type != 0) : (i < steps ? 2 : 0);
			}
			continue;
		}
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
		if (script_add(at, &e)) {
			rc = -1;
			break;
		}
		n++;
	}
	fclose(fp);
	WN.scr_t0 = mono_ns(CLOCK_MONOTONIC);
	if (!rc)
		fprintf(stderr, "umview: --events: %d events over %llu ms\n", n, (unsigned long long)at);
	return rc;
}

/* the script's events that are due go into SDL's queue, as real ones would */
static void script_tick(void)
{
	const uint64_t now = mono_ns(CLOCK_MONOTONIC);
	while (WN.scr_i < WN.scr_n && now >= WN.scr_t0 + WN.scr[WN.scr_i].at_ms * 1000000ull) {
		if (WN.sdl.PushEvent(&WN.scr[WN.scr_i].e) != 1)
			fprintf(stderr, "umview: --events: SDL_PushEvent: %s\n", WN.sdl.GetError());
		WN.scr_i++;
	}
}

/* ---------------- CPU consumer ---------------- */
static uint64_t check_frame(const uint8_t *base, uint64_t size, const struct umshare_frame *f, int64_t *bytes)
{
	uint64_t h = 0;
	*bytes = 0;
	if (f->px_off == UMSHARE_NO_PIXELS || (uint64_t)f->stride < (uint64_t)f->src_w * 4 || f->px_off > size ||
	    (uint64_t)f->stride * f->src_h > size - f->px_off)
		return 0;
	for (uint32_t i = 0; i < f->ndamage && i < UMSHARE_MAX_DAMAGE; i++) {
		const struct umdisp_rect *r = &f->damage[i];
		if (r->x0 < 0 || r->y0 < 0 || r->x1 > (int32_t)f->src_w || r->y1 > (int32_t)f->src_h)
			continue;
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
		else if (!strcmp(argv[i], "--lag") && i + 1 < argc) {
			char tail = 0;
			LG.on = sscanf(argv[++i], "%d,%d%c", &LG.x0, &LG.y0, &tail) == 2 ? 1 : -1;
		}
		else if (!strcmp(argv[i], "--lag-save") && i + 1 < argc) LG.save = argv[++i];
		else if (!strcmp(argv[i], "--lag-box") && i + 1 < argc) {
			char tail = 0;
			LG.box_on = sscanf(argv[++i], "%d,%d,%d,%d%c", &LG.box[0], &LG.box[1], &LG.box[2], &LG.box[3],
			                   &tail) == 4 ? 1 : -1;
		}
		else path = argv[i];
	}
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	if (!path || strlen(path) >= sizeof(sa.sun_path) || (events && !use_win) || LG.on < 0 || (LG.on && !use_win) ||
	    (LG.on && events) || (LG.save && !LG.on) || LG.box_on < 0 || (LG.box_on && !LG.on)) {
		fprintf(stderr, "usage: umview [--vk|--check|--window] [--verify] [--events FILE | --lag X,Y "
		        "[--lag-box L,T,R,B] [--lag-save DIR]] [--frames N] [--quiet] SOCKET\n");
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
	union { char buf[CMSG_SPACE(2 * sizeof(int))]; struct cmsghdr align; } u;
	struct iovec iov = { &hl, sizeof(hl) };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
	int fd = -1, fd2 = -1;
	if (recvmsg(s, &mh, MSG_CMSG_CLOEXEC) != (ssize_t)sizeof(hl) || hl.magic != UMSHARE_MAGIC ||
	    hl.version != UMSHARE_VERSION) {
		fprintf(stderr, "umview: bad hello (this umview speaks version %u)\n", UMSHARE_VERSION);
		return 1;
	}
	struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
	if (c && c->cmsg_type == SCM_RIGHTS) {
		const size_t nfd = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		int fds[2] = { -1, -1 };
		memcpy(fds, CMSG_DATA(c), (nfd < 2 ? nfd : 2) * sizeof(int));
		fd = fds[0];
		fd2 = nfd >= 2 && (hl.flags & UMSHARE_HELLO_FD2) ? fds[1] : -1;
	}
	/* one read-only shared mapping of all of guest RAM (pic=1: of the device's memory BAR): page cache pages of the
	   memfd, write-back cached, the same physical pages the guest renders into. Untouched pages cost nothing. The
	   second fd (pic=1: the picture memory), when given, is mapped the same way. */
	uint8_t *base = fd >= 0 ? mmap(NULL, hl.fd_size, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
	if (base == MAP_FAILED) {
		perror("umview: mmap guest RAM");
		return 1;
	}
	uint8_t *base2 = fd2 >= 0 && hl.fd2_size ? mmap(NULL, hl.fd2_size, PROT_READ, MAP_SHARED, fd2, 0) : NULL;
	if (base2 == MAP_FAILED) {
		perror("umview: mmap the second fd");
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
	uint64_t nbad = 0, nviews = 0, nsegframes = 0, nskip = 0;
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
				script_tick();
				lag_tick();
				if (LG.done) {
					closed = 1;
					rc |= LG.failed;
					break;
				}
				if (win_pump()) {
					closed = 1;
					break;
				}
				int pr = poll(&pf, 1, 2);   /* the window's events at most 2 ms late */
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
		/* the fds the frame names: 0 the first, 1 the second (when the HELLO gave one) */
		if (f.px_fd > 1 || (f.px_fd == 1 && !base2))
			f.px_off = UMSHARE_NO_PIXELS;
		if (f.cursor_fd > 1 || (f.cursor_fd == 1 && !base2))
			f.cursor_enable = 0;
		const uint8_t *fb = f.px_fd == 1 && base2 ? base2 : base;
		const uint8_t *cbase = f.cursor_fd == 1 && base2 ? base2 : base;
		const uint64_t csize = f.cursor_fd == 1 && base2 ? hl.fd2_size : hl.fd_size;
		struct umshare_hello hv = hl;
		if (f.px_fd == 1 && base2)
			hv.fd_size = hl.fd2_size;
		if (f.px_off == UMSHARE_SEGS && f.px_fd != 0)
			f.px_off = UMSHARE_NO_PIXELS;     /* a segment list is always of the first fd */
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
		/* --window: a frame with a newer one already waiting is not drawn, only ACKed; its damage goes with the next
		   one, so the window always shows the newest picture */
		int all = 0;
		if (use_win && !verify) {
			struct pollfd q = { .fd = s, .events = POLLIN };
			if (poll(&q, 1, 0) == 1 && (q.revents & POLLIN)) {
				carry_add(&f);
				struct umshare_ack a = { .type = UMSHARE_ACK, .flags = UMSHARE_ACK_PASSED, .seq = f.seq,
				                         .done_ns = mono_ns(CLOCK_MONOTONIC) };
				send(s, &a, sizeof(a), MSG_NOSIGNAL);
				n++;
				nskip++;
				continue;
			}
			all = carry_take(&f);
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
			bytes = win_frame(cbase, csize, fb, hv.fd_size, &f, all, verify, &vbad);
			if (bytes < 0) {
				rc = 1;
				break;
			}
			nbad += (uint64_t)vbad;
		} else {
			h = check_frame(fb, hv.fd_size, &f, &bytes);
		}
		/* --window: the pixels are in the texture now, so the ACK (which lets xnu-um reuse the buffer) goes before
		   the present */
		uint64_t done = mono_ns(CLOCK_MONOTONIC), cpu = mono_ns(CLOCK_THREAD_CPUTIME_ID) - c0;
		struct umshare_ack a = { .type = UMSHARE_ACK, .seq = f.seq, .done_ns = done, .upload_bytes = (uint64_t)bytes,
		                         .cpu_ns = cpu };
		send(s, &a, sizeof(a), MSG_NOSIGNAL);
		if (use_win) {
			win_draw();
			const uint64_t tp = mono_ns(CLOCK_MONOTONIC);   /* the present call has returned */
			if (WN.shown)
				win_shown(f.seq, tp);
			if (f.ndamage || all) {
				win_in_sample(tp);
				lag_frame(tp);
			}
			if (LG.on && !LG.started && lag_start(tp + 2000000000ull)) {
				rc = 1;
				break;
			}
		}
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
		if (LG.on && !LG.done && !rc) {           /* no summary line: say so, and fail */
			printf("umview: lag: stopped: the %s before the run ended\n",
			       gone ? "connection ended" : closed ? "window was closed" : "frames ran out");
			fflush(stdout);
			rc = 1;
		}
		fprintf(stderr, "umview: %s; %llu input events sent%s; the guest goes on\n",
		        closed ? "window closed" : gone ? "xnu-um closed the connection" : "done",
		        (unsigned long long)WN.inputs, WN.ninputs_dropped ? " (some could not be sent)" : "");
		/* input -> the first changed frame on the screen (stdout, beside the frame line below) */
		if (WN.in_n) {
			qsort(WN.in_lat, WN.in_n, sizeof(*WN.in_lat), cmp_u64);
			const uint32_t k = WN.in_n - 1;
			printf("umview: input->changed frame: %u samples, p50 %llu us p90 %llu us p99 %llu us max %llu us\n",
			       WN.in_n, (unsigned long long)(WN.in_lat[k / 2] / 1000),
			       (unsigned long long)(WN.in_lat[(uint64_t)k * 90 / 100] / 1000),
			       (unsigned long long)(WN.in_lat[(uint64_t)k * 99 / 100] / 1000),
			       (unsigned long long)(WN.in_lat[k] / 1000));
		} else {
			printf("umview: input->changed frame: 0 samples\n");
		}
		printf("umview: %llu frames passed over (a newer one was waiting), their damage shown with the next\n",
		       (unsigned long long)nskip);
		free(WN.in_lat);
		win_close();
	}
	if (verify) {
		printf("umview: verify: %s (%llu transient mismatching frames)\n", vbad ? "LAST FRAME MISMATCHES" : "last frame matches guest memory",
		       (unsigned long long)nbad);
		if (vbad)
			rc = 2;
	}
	const uint64_t ns = n - nskip;   /* the frames shown: the averages are over these */
	if (ns)
		printf("umview: %llu frames; per frame: damage %llu px, %s %llu B, viewer cpu %llu us, vblank->done avg %llu us max %llu us; "
		       "%s\n", (unsigned long long)ns, (unsigned long long)(sum_px / ns),
		       use_vk ? "GPU DMA" : use_win ? "texture upload" : "read in place", (unsigned long long)(sum_bytes / ns),
		       (unsigned long long)(sum_cpu / ns / 1000), (unsigned long long)(sum_lat / ns / 1000),
		       (unsigned long long)(max_lat / 1000),
		       use_win ? "uploaded from the mapping, damaged rectangles only" : "CPU copies by viewer: 0 B");
	if (nsegframes)
		printf("umview: %llu frames from segment lists (v2), %llu views built\n", (unsigned long long)nsegframes,
		       (unsigned long long)nviews);
	fflush(stdout);
	return rc;
}
