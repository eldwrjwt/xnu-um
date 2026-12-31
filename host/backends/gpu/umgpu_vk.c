/*
 * UMGPU host backend: Vulkan loading and device bring-up.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umgpu_internal.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int umgpu_vk_load(struct umgpu_vk *vk)
{
	memset(vk, 0, sizeof(*vk));
	vk->lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
	if (!vk->lib)
		vk->lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
	if (!vk->lib)
		return -1;
	*(void **)&vk->vkGetInstanceProcAddr = dlsym(vk->lib, "vkGetInstanceProcAddr");
	if (!vk->vkGetInstanceProcAddr)
		return -1;
	vk->vkCreateInstance = (PFN_vkCreateInstance)vk->vkGetInstanceProcAddr(NULL, "vkCreateInstance");
	vk->vkEnumerateInstanceVersion =
		(PFN_vkEnumerateInstanceVersion)vk->vkGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
	return vk->vkCreateInstance ? 0 : -1;
}

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
	for (uint32_t i = 0; i < n; i++)
		if (!strcmp(e[i].extensionName, name))
			return 1;
	return 0;
}

int umgpu_find_memtype(struct umgpu_dev *d, uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid)
{
	for (uint32_t i = 0; i < d->memprops.memoryTypeCount; i++) {
		VkMemoryPropertyFlags f = d->memprops.memoryTypes[i].propertyFlags;
		if ((bits & (1u << i)) && (f & want) == want && !(f & avoid))
			return (int)i;
	}
	if (avoid)
		return umgpu_find_memtype(d, bits, want, 0);
	return -1;
}

int umgpu_vk_init(struct umgpu_dev *d, const char **why)
{
	struct umgpu_vk *vk = &d->vk;
#ifdef UMGPU_MTL_ONLY
	/* the fast-mode host is a static program that shares its memory with the guest's programs: a Vulkan driver cannot be loaded into it */
	if (d->cfg.mtl) {
		snprintf(d->props.deviceName, sizeof(d->props.deviceName), "xnu-um metal only");
		return 0;
	}
	*why = "no Vulkan in the fast-mode host";
	return -1;
#endif
	if (umgpu_vk_load(vk)) {
		*why = "libvulkan.so.1 not found";
		return -1;
	}
	uint32_t iver = VK_API_VERSION_1_0;
	if (vk->vkEnumerateInstanceVersion)
		vk->vkEnumerateInstanceVersion(&iver);
	if (iver < VK_API_VERSION_1_3) {
		*why = "Vulkan loader < 1.3";
		return -1;
	}
	VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "xnu-um-gpu",
	                          .pEngineName = "umgpu", .apiVersion = VK_API_VERSION_1_3 };
	const char *layers[] = { "VK_LAYER_KHRONOS_validation" };
	VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
	                             .enabledLayerCount = d->cfg.validation ? 1 : 0, .ppEnabledLayerNames = layers };
	VkResult r = vk->vkCreateInstance(&ici, NULL, &d->inst);
	if (r != VK_SUCCESS && d->cfg.validation) {
		ici.enabledLayerCount = 0;
		r = vk->vkCreateInstance(&ici, NULL, &d->inst);
	}
	if (r != VK_SUCCESS) {
		*why = "vkCreateInstance failed";
		return -1;
	}
#define X(f) vk->f = (PFN_##f)vk->vkGetInstanceProcAddr(d->inst, #f);
	UMGPU_VK_INSTANCE_FNS(X)
#undef X
	uint32_t n = 0;
	vk->vkEnumeratePhysicalDevices(d->inst, &n, NULL);
	if (n == 0) {
		*why = "no Vulkan physical device";
		return -1;
	}
	VkPhysicalDevice *pds = calloc(n, sizeof(*pds));
	vk->vkEnumeratePhysicalDevices(d->inst, &n, pds);
	d->pdev = VK_NULL_HANDLE;
	for (uint32_t i = 0; i < n && !d->pdev; i++) {
		VkPhysicalDeviceProperties p;
		vk->vkGetPhysicalDeviceProperties(pds[i], &p);
		if (p.apiVersion < VK_API_VERSION_1_3)
			continue;
		if (d->cfg.device_match && !strstr(p.deviceName, d->cfg.device_match))
			continue;
		d->pdev = pds[i];
	}
	free(pds);
	if (!d->pdev) {
		*why = "no Vulkan 1.3 device (matching)";
		return -1;
	}
	vk->vkGetPhysicalDeviceProperties(d->pdev, &d->props);
	vk->vkGetPhysicalDeviceMemoryProperties(d->pdev, &d->memprops);

	uint32_t nq = 0;
	vk->vkGetPhysicalDeviceQueueFamilyProperties(d->pdev, &nq, NULL);
	VkQueueFamilyProperties *qf = calloc(nq, sizeof(*qf));
	vk->vkGetPhysicalDeviceQueueFamilyProperties(d->pdev, &nq, qf);
	d->qfam = UINT32_MAX;
	for (uint32_t i = 0; i < nq; i++)
		if ((qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
		    (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
			d->qfam = i;
			break;
		}
	free(qf);
	if (d->qfam == UINT32_MAX) {
		*why = "no graphics+compute queue";
		return -1;
	}

	uint32_t ne = 0;
	vk->vkEnumerateDeviceExtensionProperties(d->pdev, NULL, &ne, NULL);
	VkExtensionProperties *ext = calloc(ne ? ne : 1, sizeof(*ext));
	vk->vkEnumerateDeviceExtensionProperties(d->pdev, NULL, &ne, ext);
	const char *want[4];
	uint32_t nwant = 0;
	d->has_push_desc = has_ext(ext, ne, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
	if (d->has_push_desc)
		want[nwant++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
	d->has_host_import = has_ext(ext, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) && !d->cfg.force_shadow;
	if (d->has_host_import)
		want[nwant++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
	free(ext);

	if (d->has_host_import) {
		VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
		VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &hp };
		vk->vkGetPhysicalDeviceProperties2(d->pdev, &p2);
		d->host_ptr_align = hp.minImportedHostPointerAlignment;
	}

	VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
	VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13 };
	VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12 };
	vk->vkGetPhysicalDeviceFeatures2(d->pdev, &f2);
	if (!f12.timelineSemaphore || !f13.dynamicRendering || !f13.synchronization2) {
		*why = "device lacks timelineSemaphore/dynamicRendering/synchronization2";
		return -1;
	}
	/* enable what Metal translation needs, if present */
	VkPhysicalDeviceVulkan13Features e13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
		.dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE, .maintenance4 = f13.maintenance4 };
	VkPhysicalDeviceVulkan12Features e12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
		.pNext = &e13, .timelineSemaphore = VK_TRUE, .bufferDeviceAddress = f12.bufferDeviceAddress,
		.descriptorIndexing = f12.descriptorIndexing, .scalarBlockLayout = f12.scalarBlockLayout,
		.shaderFloat16 = f12.shaderFloat16, .shaderInt8 = f12.shaderInt8,
		.storageBuffer8BitAccess = f12.storageBuffer8BitAccess,
		.uniformAndStorageBuffer8BitAccess = f12.uniformAndStorageBuffer8BitAccess };
	VkPhysicalDeviceFeatures2 e2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &e12 };
	e2.features.independentBlend = f2.features.independentBlend;
	e2.features.depthClamp = f2.features.depthClamp;
	e2.features.fillModeNonSolid = f2.features.fillModeNonSolid;
	e2.features.samplerAnisotropy = f2.features.samplerAnisotropy;
	e2.features.textureCompressionBC = f2.features.textureCompressionBC;
	e2.features.textureCompressionASTC_LDR = f2.features.textureCompressionASTC_LDR;
	e2.features.shaderInt16 = f2.features.shaderInt16;
	e2.features.imageCubeArray = f2.features.imageCubeArray;
	e2.features.multiDrawIndirect = f2.features.multiDrawIndirect;
	e2.features.drawIndirectFirstInstance = f2.features.drawIndirectFirstInstance;
	e2.features.fragmentStoresAndAtomics = f2.features.fragmentStoresAndAtomics;
	e2.features.vertexPipelineStoresAndAtomics = f2.features.vertexPipelineStoresAndAtomics;
	e2.features.shaderStorageImageWriteWithoutFormat = f2.features.shaderStorageImageWriteWithoutFormat;
	e2.features.dualSrcBlend = f2.features.dualSrcBlend;
	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = d->qfam,
	                                .queueCount = 1, .pQueuePriorities = &prio };
	VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &e2, .queueCreateInfoCount = 1,
	                           .pQueueCreateInfos = &qci, .enabledExtensionCount = nwant, .ppEnabledExtensionNames = want };
	r = vk->vkCreateDevice(d->pdev, &dci, NULL, &d->dev);
	if (r != VK_SUCCESS) {
		*why = "vkCreateDevice failed";
		return -1;
	}
#define X(f) vk->f = (PFN_##f)vk->vkGetDeviceProcAddr(d->dev, #f); if (!vk->f) { *why = "missing " #f; return -1; }
	UMGPU_VK_DEVICE_FNS(X)
#undef X
#define X(f) vk->f = (PFN_##f)vk->vkGetDeviceProcAddr(d->dev, #f);
	UMGPU_VK_DEVICE_EXT_FNS(X)
#undef X
	if (!vk->vkGetMemoryHostPointerPropertiesEXT)
		d->has_host_import = 0;
	if (!vk->vkCmdPushDescriptorSetKHR)
		d->has_push_desc = 0;
	vk->vkGetDeviceQueue(d->dev, d->qfam, 0, &d->queue);

	VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = d->qfam };
	if (vk->vkCreateCommandPool(d->dev, &pci, NULL, &d->internal_pool) != VK_SUCCESS) {
		*why = "vkCreateCommandPool failed";
		return -1;
	}
	VkSemaphoreTypeCreateInfo st = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
	                                 .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0 };
	VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st };
	if (vk->vkCreateSemaphore(d->dev, &sci, NULL, &d->progress) != VK_SUCCESS) {
		*why = "timeline semaphore creation failed";
		return -1;
	}
	return 0;
}

void umgpu_vk_fini(struct umgpu_dev *d)
{
	struct umgpu_vk *vk = &d->vk;
	if (d->dev) {
		vk->vkDeviceWaitIdle(d->dev);
		if (d->progress)
			vk->vkDestroySemaphore(d->dev, d->progress, NULL);
		if (d->internal_pool)
			vk->vkDestroyCommandPool(d->dev, d->internal_pool, NULL);
		vk->vkDestroyDevice(d->dev, NULL);
	}
	if (d->inst)
		vk->vkDestroyInstance(d->inst, NULL);
	if (vk->lib)
		dlclose(vk->lib);
}
