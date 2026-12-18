// SPDX-License-Identifier: MIT
// Unified Pure-Vulkan + automatic lazy D3D12-fallback HLX server for Kyty's native upscaler boundary.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include "ffx_api.h"
#include "ffx_api_types.h"
#include "ffx_api_vk.h"
#include "ffx_upscale.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <sched.h>
#include <string>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#define HLX_VK_ONLY_NO_D3D12
#ifndef HLX_FSR_ONLY
#include "hlx_dlss_ngx.h"
#endif
#include "hlx_wire.h"
#include "hlx_ffx.h"

using CreateFn   = ffxReturnCode_t(__attribute__((ms_abi)) *)(ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
using DispatchFn = ffxReturnCode_t(__attribute__((ms_abi)) *)(ffxContext*, const ffxDispatchDescHeader*);
using QueryFn    = ffxReturnCode_t(__attribute__((ms_abi)) *)(ffxContext*, ffxQueryDescHeader*);
using DestroyFn  = ffxReturnCode_t(__attribute__((ms_abi)) *)(ffxContext*, const ffxAllocationCallbacks*);

static void RunAtTopClock() {
	if (const char* v = getenv("KYTY_UCLAMP"); v != nullptr && strcmp(v, "0") == 0) return;
#ifdef SYS_sched_setattr
	struct {
		uint32_t size, policy;
		uint64_t flags;
		int32_t  nice;
		uint32_t priority;
		uint64_t runtime, deadline, period;
		uint32_t util_min, util_max;
	} attr {};
	attr.size     = sizeof(attr);
	attr.flags    = 0x18u | 0x20u; // SCHED_FLAG_KEEP_ALL | SCHED_FLAG_UTIL_CLAMP_MIN
	attr.util_min = 1024;
	syscall(SYS_sched_setattr, 0, &attr, 0);
#endif
}

static VkFormat Gfx10ToVk(uint32_t gfx10) {
	switch (gfx10) {
		case 1: return VK_FORMAT_R8_UNORM;
		case 13: return VK_FORMAT_R16_SFLOAT;
		case 22: return VK_FORMAT_R32_SFLOAT;
		case 29: return VK_FORMAT_R16G16_SFLOAT;
		case 36: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
		case 71: return VK_FORMAT_R16G16B16A16_SFLOAT;
		default: return VK_FORMAT_UNDEFINED;
	}
}

static void CheckVk(VkResult r, const char* what) {
	if (r != VK_SUCCESS) {
		printf("HLX_SERVER FAIL vulkan %s %d\n", what, (int)r);
		fflush(stdout);
		exit(3);
	}
}

static std::string ResolveVkDllPath(const char* arg1) {
	if (const char* env_vk = getenv("KYTY_HLX_VK_DLL"); env_vk != nullptr && env_vk[0] != '\0') return env_vk;
	std::string p(arg1);
	const char* suffix = "amd_fidelityfx_upscaler_dx12.dll";
	if (p.size() >= strlen(suffix) && p.compare(p.size() - strlen(suffix), strlen(suffix), suffix) == 0) {
		p.replace(p.size() - strlen(suffix), strlen(suffix), "amd_fidelityfx_upscaler_vk.dll");
	}
	return p;
}

static bool FileExistsWin(const char* path) {
	if (!path || !path[0]) return false;
	const DWORD attr = GetFileAttributesA(path);
	return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static int RunVulkan(int conn, const Layout& lay, const std::string& vk_dll_path, const char* dlss_path,
                     HMODULE preloaded_dlss, const char* dlss_appdata, bool want_dlss_e) {
	HMODULE vk_lib = LoadLibraryA("vulkan-1.dll");
	if (!vk_lib) {
		printf("HLX_SERVER FAIL LoadLibrary vulkan-1.dll err=%lu\n", GetLastError());
		return 5;
	}
	auto gipa             = (PFN_vkGetInstanceProcAddr)GetProcAddress(vk_lib, "vkGetInstanceProcAddr");
	auto vkCreateInstance = (PFN_vkCreateInstance)gipa(nullptr, "vkCreateInstance");

	VkApplicationInfo app {VK_STRUCTURE_TYPE_APPLICATION_INFO};
	app.pApplicationName = "hlx_server_vk";
	app.apiVersion       = VK_API_VERSION_1_3;
	VkInstanceCreateInfo ici {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	ici.pApplicationInfo = &app;
	VkInstance instance  = VK_NULL_HANDLE;
	CheckVk(vkCreateInstance(&ici, nullptr, &instance), "instance");

#define INST_FN(n) auto n = (PFN_##n)gipa(instance, #n);
	INST_FN(vkEnumeratePhysicalDevices)
	INST_FN(vkGetPhysicalDeviceProperties)
	INST_FN(vkGetPhysicalDeviceFeatures2)
	INST_FN(vkGetPhysicalDeviceMemoryProperties)
	INST_FN(vkGetPhysicalDeviceQueueFamilyProperties)
	INST_FN(vkEnumerateDeviceExtensionProperties)
	INST_FN(vkCreateDevice)
	INST_FN(vkGetDeviceProcAddr)
#undef INST_FN

	uint32_t dev_count = 0;
	CheckVk(vkEnumeratePhysicalDevices(instance, &dev_count, nullptr), "enum devs count");
	std::vector<VkPhysicalDevice> phys_devs(dev_count);
	CheckVk(vkEnumeratePhysicalDevices(instance, &dev_count, phys_devs.data()), "enum devs");
	VkPhysicalDevice           physical = VK_NULL_HANDLE;
	VkPhysicalDeviceProperties dev_props {};
	for (auto d: phys_devs) {
		VkPhysicalDeviceProperties p {};
		vkGetPhysicalDeviceProperties(d, &p);
		if (p.vendorID == 0x1002 && p.deviceID == 0x13fe) {
			physical  = d;
			dev_props = p;
			break;
		}
	}
	if (!physical && !phys_devs.empty()) {
		physical = phys_devs[0];
		vkGetPhysicalDeviceProperties(physical, &dev_props);
	}
	if (!physical) return 6;
	printf("HLX_SERVER_VK device: %s (vendor=0x%04x device=0x%04x api=%u.%u.%u)\n", dev_props.deviceName, dev_props.vendorID,
	       dev_props.deviceID, VK_VERSION_MAJOR(dev_props.apiVersion), VK_VERSION_MINOR(dev_props.apiVersion),
	       VK_VERSION_PATCH(dev_props.apiVersion));

	// Queue selection:
	// - HLX FSR 4 defaults to async compute (family=1): 4.19-4.45 ms on Yotei/Demon's Souls vs 7.17 ms on direct.
	// - HLX DLSS Model E defaults to direct (family=0): GTA VI drives 16 KFD async compute queues on MEC.
	// - KYTY_HLX_QUEUE=compute|direct overrides either default.
	bool want_compute = !want_dlss_e;
	const char* qenv = getenv("KYTYPS5_HLX_QUEUE");
	if (qenv == nullptr || qenv[0] == '\0') qenv = getenv("KYTY_HLX_QUEUE");
	if (qenv != nullptr && qenv[0] != '\0') {
		if (strcmp(qenv, "compute") == 0) want_compute = true;
		else if (strcmp(qenv, "direct") == 0) want_compute = false;
	}
	uint32_t qf_count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(physical, &qf_count, nullptr);
	std::vector<VkQueueFamilyProperties> qfs(qf_count);
	vkGetPhysicalDeviceQueueFamilyProperties(physical, &qf_count, qfs.data());
	uint32_t q_family = UINT32_MAX;
	for (uint32_t i = 0; i < qf_count; i++) {
		const auto f = qfs[i].queueFlags;
		if (want_compute) {
			if ((f & VK_QUEUE_COMPUTE_BIT) && !(f & VK_QUEUE_GRAPHICS_BIT)) {
				q_family = i;
				break;
			}
		} else {
			if ((f & VK_QUEUE_GRAPHICS_BIT) && (f & VK_QUEUE_COMPUTE_BIT)) {
				q_family = i;
				break;
			}
		}
	}
	if (q_family == UINT32_MAX) {
		for (uint32_t i = 0; i < qf_count; i++) {
			if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
				q_family = i;
				break;
			}
		}
	}
	printf("HLX_SERVER queue %s (family=%u, backend=vulkan)\n", want_compute ? "compute" : "direct", q_family);

	VkPhysicalDeviceVulkan13Features feat13 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	VkPhysicalDeviceVulkan12Features feat12 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	VkPhysicalDeviceVulkan11Features feat11 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
	VkPhysicalDeviceFeatures2        feat2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
	feat2.pNext  = &feat11;
	feat11.pNext = &feat12;
	feat12.pNext = &feat13;
	vkGetPhysicalDeviceFeatures2(physical, &feat2);
	feat2.features.robustBufferAccess       = VK_FALSE;
	feat13.robustImageAccess                = VK_FALSE;
	feat12.bufferDeviceAddressCaptureReplay = VK_FALSE;

	uint32_t ext_count = 0;
	vkEnumerateDeviceExtensionProperties(physical, nullptr, &ext_count, nullptr);
	std::vector<VkExtensionProperties> avail_exts(ext_count);
	vkEnumerateDeviceExtensionProperties(physical, nullptr, &ext_count, avail_exts.data());
	auto has_ext = [&](const char* e) {
		for (const auto& x: avail_exts)
			if (strcmp(x.extensionName, e) == 0) return true;
		return false;
	};
	std::vector<const char*> exts;
	for (const char* want: {VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
	                        VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME, VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
	                        VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME, VK_KHR_16BIT_STORAGE_EXTENSION_NAME,
	                        VK_KHR_8BIT_STORAGE_EXTENSION_NAME, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME,
	                        VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,
	                        VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME}) {
		if (has_ext(want)) exts.push_back(want);
	}

	float                   prio = 1.0f;
	VkDeviceQueueCreateInfo qci {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
	qci.queueFamilyIndex = q_family;
	qci.queueCount       = 1;
	qci.pQueuePriorities = &prio;

	VkDeviceCreateInfo dci {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
	dci.pNext                   = &feat2;
	dci.queueCreateInfoCount    = 1;
	dci.pQueueCreateInfos       = &qci;
	dci.enabledExtensionCount   = (uint32_t)exts.size();
	dci.ppEnabledExtensionNames = exts.data();

	VkDevice device = VK_NULL_HANDLE;
	CheckVk(vkCreateDevice(physical, &dci, nullptr, &device), "device");

#define DEV_FN(n) auto n = (PFN_##n)vkGetDeviceProcAddr(device, #n);
	DEV_FN(vkGetDeviceQueue)
	DEV_FN(vkDeviceWaitIdle)
	DEV_FN(vkQueueWaitIdle)
	DEV_FN(vkQueueSubmit)
	DEV_FN(vkCreateCommandPool)
	DEV_FN(vkResetCommandPool)
	DEV_FN(vkAllocateCommandBuffers)
	DEV_FN(vkBeginCommandBuffer)
	DEV_FN(vkEndCommandBuffer)
	DEV_FN(vkCreateFence)
	DEV_FN(vkResetFences)
	DEV_FN(vkWaitForFences)
	DEV_FN(vkCreateQueryPool)
	DEV_FN(vkDestroyQueryPool)
	DEV_FN(vkCmdResetQueryPool)
	DEV_FN(vkCmdWriteTimestamp)
	DEV_FN(vkGetQueryPoolResults)
	DEV_FN(vkCreateImageView)
	DEV_FN(vkGetImageMemoryRequirements)
	DEV_FN(vkCmdPipelineBarrier)
#undef DEV_FN

	VkQueue queue = VK_NULL_HANDLE;
	vkGetDeviceQueue(device, q_family, 0, &queue);

	VkPhysicalDeviceMemoryProperties mem_props {};
	vkGetPhysicalDeviceMemoryProperties(physical, &mem_props);

	VkCommandPool   cmd_pool[2] {};
	VkCommandBuffer cmd_buf[2] {};
	for (int i = 0; i < 2; i++) {
		VkCommandPoolCreateInfo cpci {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		cpci.flags            = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
		cpci.queueFamilyIndex = q_family;
		CheckVk(vkCreateCommandPool(device, &cpci, nullptr, &cmd_pool[i]), "cmd_pool");
		VkCommandBufferAllocateInfo cbai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		cbai.commandPool        = cmd_pool[i];
		cbai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cbai.commandBufferCount = 1;
		CheckVk(vkAllocateCommandBuffers(device, &cbai, &cmd_buf[i]), "cmd_buf");
	}
	VkFenceCreateInfo fci {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	VkFence           fence = VK_NULL_HANDLE;
	CheckVk(vkCreateFence(device, &fci, nullptr, &fence), "fence");

	const auto env_on = [](const char* name) {
		const char* value = getenv(name);
		return value && value[0] == '1';
	};
	const bool timing = env_on("KYTY_HLX_TIMING");
	const char* log_path = getenv("KYTY_NATIVE_UPSCALER_LOG");
	VkQueryPool qpool = VK_NULL_HANDLE;
	if (timing || env_on("KYTY_NATIVE_UPSCALER_STALL") || (log_path && *log_path)) {
		VkQueryPoolCreateInfo qpci {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		qpci.queryType  = VK_QUERY_TYPE_TIMESTAMP;
		qpci.queryCount = 2;
		CheckVk(vkCreateQueryPool(device, &qpci, nullptr, &qpool), "qpool");
	}

	void* host_vk       = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
	using HostProc      = void*(__attribute__((sysv_abi))*)(VkDevice, const char*);
	using HostCreateImg = VkResult(__attribute__((sysv_abi))*)(VkDevice, const VkImageCreateInfo*, const VkAllocationCallbacks*, VkImage*);
	using HostAllocMem  = VkResult(__attribute__((sysv_abi))*)(VkDevice, const VkMemoryAllocateInfo*, const VkAllocationCallbacks*, VkDeviceMemory*);
	using HostBindImg   = VkResult(__attribute__((sysv_abi))*)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize);
	using HostGetFd     = VkResult(__attribute__((sysv_abi))*)(VkDevice, const VkMemoryGetFdInfoKHR*, int*);
	auto  client        = reinterpret_cast<const uint64_t*>(device);
	auto  native_device = reinterpret_cast<VkDevice>(*reinterpret_cast<const uint64_t*>(client[1]));
	auto  host_gdpa     = host_vk ? reinterpret_cast<HostProc>(dlsym(host_vk, "vkGetDeviceProcAddr")) : nullptr;
	auto  host_create   = host_gdpa ? reinterpret_cast<HostCreateImg>(host_gdpa(native_device, "vkCreateImage")) : nullptr;
	auto  host_alloc    = host_gdpa ? reinterpret_cast<HostAllocMem>(host_gdpa(native_device, "vkAllocateMemory")) : nullptr;
	auto  host_bind     = host_gdpa ? reinterpret_cast<HostBindImg>(host_gdpa(native_device, "vkBindImageMemory")) : nullptr;
	auto  host_get_fd   = host_gdpa ? reinterpret_cast<HostGetFd>(host_gdpa(native_device, "vkGetMemoryFdKHR")) : nullptr;
	// KYTY_HLX_EARLY_START: the job is submitted on the host device itself, waiting for the title's fence (a sync_file
	// imported into a host semaphore). Winevulkan's objects keep the host handle first (as for the device above); the
	// queue's is checked against the host's own vkGetDeviceQueue. Unavailable: the fence is waited for on the CPU.
	using HostGetQueue   = void(__attribute__((sysv_abi))*)(VkDevice, uint32_t, uint32_t, VkQueue*);
	using HostCreateSem  = VkResult(__attribute__((sysv_abi))*)(VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore*);
	using HostImportSem  = VkResult(__attribute__((sysv_abi))*)(VkDevice, const VkImportSemaphoreFdInfoKHR*);
	using HostCreateFen  = VkResult(__attribute__((sysv_abi))*)(VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence*);
	using HostResetFen   = VkResult(__attribute__((sysv_abi))*)(VkDevice, uint32_t, const VkFence*);
	using HostWaitFen    = VkResult(__attribute__((sysv_abi))*)(VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t);
	using HostSubmit     = VkResult(__attribute__((sysv_abi))*)(VkQueue, uint32_t, const VkSubmitInfo*, VkFence);
	auto  host_get_queue = host_gdpa ? reinterpret_cast<HostGetQueue>(host_gdpa(native_device, "vkGetDeviceQueue")) : nullptr;
	auto  host_sem_new   = host_gdpa ? reinterpret_cast<HostCreateSem>(host_gdpa(native_device, "vkCreateSemaphore")) : nullptr;
	auto  host_sem_imp   = host_gdpa ? reinterpret_cast<HostImportSem>(host_gdpa(native_device, "vkImportSemaphoreFdKHR")) : nullptr;
	auto  host_fen_new   = host_gdpa ? reinterpret_cast<HostCreateFen>(host_gdpa(native_device, "vkCreateFence")) : nullptr;
	auto  host_fen_reset = host_gdpa ? reinterpret_cast<HostResetFen>(host_gdpa(native_device, "vkResetFences")) : nullptr;
	auto  host_fen_wait  = host_gdpa ? reinterpret_cast<HostWaitFen>(host_gdpa(native_device, "vkWaitForFences")) : nullptr;
	auto  host_submit    = host_gdpa ? reinterpret_cast<HostSubmit>(host_gdpa(native_device, "vkQueueSubmit")) : nullptr;
	auto  host_of        = [](const void* wrapped) { return *reinterpret_cast<const uint64_t*>(reinterpret_cast<const uint64_t*>(wrapped)[1]); };
	VkQueue     native_queue = VK_NULL_HANDLE;
	VkSemaphore native_sem   = VK_NULL_HANDLE;
	VkFence     native_fence  = VK_NULL_HANDLE;
	bool        native_submit = false;
	bool        native_start  = false;
	if (!host_create || !host_alloc || !host_bind || !host_get_fd) {
		printf("HLX_SERVER FAIL host vk functions\n");
		return 7;
	}

	VkImage               imgs[kRegions] {};
	VkImageView           views[kRegions] {};
	VkDeviceMemory        mems[kRegions] {};
	VkImageCreateInfo     img_cis[kRegions] {};
#ifndef HLX_FSR_ONLY
	NVSDK_NGX_Resource_VK ngx_res[kRegions] {};
#endif
	int                   fds[kRegions] {-1, -1, -1, -1, -1, -1, -1};
	LayoutReply           rep {lay.magic, 0, {}};
	for (uint32_t i = 0; i < lay.count; i++) {
		const VkFormat vf = Gfx10ToVk(lay.At(i).format);
		if (vf == VK_FORMAT_UNDEFINED) return 8;
		VkExternalMemoryImageCreateInfo emi {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
		emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
		VkImageCreateInfo ic {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		ic.pNext         = &emi;
		ic.imageType     = VK_IMAGE_TYPE_2D;
		ic.format        = vf;
		ic.extent        = {lay.At(i).w, lay.At(i).h, 1};
		ic.mipLevels     = 1;
		ic.arrayLayers   = 1;
		ic.samples       = VK_SAMPLE_COUNT_1_BIT;
		ic.tiling        = VK_IMAGE_TILING_OPTIMAL;
		ic.usage         = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
		                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
		ic.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
		ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		img_cis[i]       = ic;
		CheckVk(host_create(native_device, &ic, nullptr, &imgs[i]), "host image");

		VkMemoryRequirements req {};
		vkGetImageMemoryRequirements(device, imgs[i], &req);

		uint32_t     mem_type  = UINT32_MAX;
		VkDeviceSize best_heap = 0;
		for (uint32_t t = 0; t < mem_props.memoryTypeCount; t++) {
			if ((req.memoryTypeBits & (1u << t)) == 0) continue;
			const auto flags  = mem_props.memoryTypes[t].propertyFlags;
			const auto hsize  = mem_props.memoryHeaps[mem_props.memoryTypes[t].heapIndex].size;
			const bool ok_gtt = (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0 && hsize > (1024ULL << 20);
			const bool ok_dev = (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
			if ((ok_gtt || ok_dev) && hsize > best_heap) {
				best_heap = hsize;
				mem_type  = t;
			}
		}
		if (mem_type == UINT32_MAX) return 9;

		VkImage native_image = imgs[i];
		VkMemoryDedicatedAllocateInfo ded {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
		ded.image = native_image;
		VkExportMemoryAllocateInfo exp {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
		exp.pNext       = &ded;
		exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

		VkMemoryAllocateInfo mai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		mai.pNext           = &exp;
		mai.allocationSize  = req.size;
		mai.memoryTypeIndex = mem_type;
		CheckVk(host_alloc(native_device, &mai, nullptr, &mems[i]), "host alloc");
		CheckVk(host_bind(native_device, native_image, mems[i], 0), "host bind");

		VkImageViewCreateInfo ivci {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
		ivci.image                           = imgs[i];
		ivci.viewType                        = VK_IMAGE_VIEW_TYPE_2D;
		ivci.format                          = vf;
		ivci.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
		ivci.subresourceRange.baseMipLevel   = 0;
		ivci.subresourceRange.levelCount     = 1;
		ivci.subresourceRange.baseArrayLayer = 0;
		ivci.subresourceRange.layerCount     = 1;
		CheckVk(vkCreateImageView(device, &ivci, nullptr, &views[i]), "image view");

#ifndef HLX_FSR_ONLY
		ngx_res[i].Type                                    = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
		ngx_res[i].ReadWrite                               = (i == kOutput);
		ngx_res[i].Resource.ImageViewInfo.ImageView        = views[i];
		ngx_res[i].Resource.ImageViewInfo.Image            = imgs[i];
		ngx_res[i].Resource.ImageViewInfo.SubresourceRange = ivci.subresourceRange;
		ngx_res[i].Resource.ImageViewInfo.Format           = vf;
		ngx_res[i].Resource.ImageViewInfo.Width            = lay.At(i).w;
		ngx_res[i].Resource.ImageViewInfo.Height           = lay.At(i).h;
#endif

		VkMemoryGetFdInfoKHR gfi {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
		gfi.memory     = mems[i];
		gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
		VkResult fr    = host_get_fd(native_device, &gfi, &fds[i]);
		rep.size[i]    = req.size;
		printf("HLX_SERVER export %ux%u format=%d memory_type=%u size=%llu status=%d fd=%d\n", lay.At(i).w, lay.At(i).h,
		       (int)vf, mem_type, (unsigned long long)req.size, (int)fr, fds[i]);
		if (fr != VK_SUCCESS || fds[i] < 0) rep.status = -1;
	}

	{
		VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		CheckVk(vkBeginCommandBuffer(cmd_buf[0], &bi), "init begin");
		VkImageMemoryBarrier barriers[kRegions] {};
		for (uint32_t i = 0; i < lay.count; i++) {
			barriers[i].sType                       = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			barriers[i].oldLayout                   = VK_IMAGE_LAYOUT_UNDEFINED;
			barriers[i].newLayout                   = VK_IMAGE_LAYOUT_GENERAL;
			barriers[i].srcQueueFamilyIndex         = VK_QUEUE_FAMILY_IGNORED;
			barriers[i].dstQueueFamilyIndex         = VK_QUEUE_FAMILY_IGNORED;
			barriers[i].image                       = imgs[i];
			barriers[i].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			barriers[i].subresourceRange.levelCount = 1;
			barriers[i].subresourceRange.layerCount = 1;
		}
		vkCmdPipelineBarrier(cmd_buf[0], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
		                     0, nullptr, 0, nullptr, lay.count, barriers);
		CheckVk(vkEndCommandBuffer(cmd_buf[0]), "init end");
		VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
		si.commandBufferCount = 1;
		si.pCommandBuffers    = &cmd_buf[0];
		CheckVk(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE), "init submit");
		CheckVk(vkQueueWaitIdle(queue), "init wait");
	}

	// Bypass Winevulkan Win32->Unix thunks on every frame's queue submit and fence wait when the host
	// device queue matches Winevulkan's wrapped queue handle. Also allocate native_sem for EarlyStart.
	if (host_get_queue && host_fen_new && host_fen_reset && host_fen_wait && host_submit) {
		VkQueue check = VK_NULL_HANDLE;
		host_get_queue(native_device, q_family, 0, &check);
		native_queue = reinterpret_cast<VkQueue>(host_of(queue));
		VkFenceCreateInfo fci2 {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		native_submit = check != VK_NULL_HANDLE && check == native_queue &&
		                host_fen_new(native_device, &fci2, nullptr, &native_fence) == VK_SUCCESS;
		if (native_submit && (lay.pad & kLayoutEarlyStart) != 0 && host_sem_new && host_sem_imp) {
			VkSemaphoreCreateInfo sci {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
			native_start = host_sem_new(native_device, &sci, nullptr, &native_sem) == VK_SUCCESS;
		}
	}
	if ((lay.pad & kLayoutEarlyStart) != 0) {
		printf("HLX_SERVER early start: %s\n", native_start ? "the job waits for the title's fence on the GPU"
		                                                     : "host semaphore import unavailable, the fence is waited for on the CPU");
	} else if (native_submit) {
		printf("HLX_SERVER host submit: direct libvulkan queue submit and fence wait\n");
	}
	if (!HlxSendLayoutReply(conn, lay, rep, fds)) return 7;

	CreateFn   ffx_create   = nullptr;
	DispatchFn ffx_dispatch = nullptr;
	QueryFn    ffx_query    = nullptr;
	DestroyFn  ffx_destroy  = nullptr;
	ffxContext ctx          = nullptr;
#ifndef HLX_FSR_ONLY
	HlxDlssVk  dlss_vk;
#endif

	auto load_fsr4_vk = [&]() -> bool {
		if (ffx_create) return true;
		HMODULE dll = LoadLibraryA(vk_dll_path.c_str());
		if (!dll) {
			printf("HLX_SERVER FAIL LoadLibrary %s err=%lu\n", vk_dll_path.c_str(), GetLastError());
			return false;
		}
		ffx_create   = (CreateFn)GetProcAddress(dll, "ffxCreateContext");
		ffx_dispatch = (DispatchFn)GetProcAddress(dll, "ffxDispatch");
		ffx_query    = (QueryFn)GetProcAddress(dll, "ffxQuery");
		ffx_destroy  = (DestroyFn)GetProcAddress(dll, "ffxDestroyContext");
		return ffx_create && ffx_dispatch;
	};

	auto ensure_fsr4 = [&]() -> unsigned {
		if (ctx != nullptr) return 0;
		if (!load_fsr4_vk()) return 3;
		ffxCreateBackendVKDesc backend {};
		backend.header.type                    = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
		backend.deviceContext.vkDevice         = device;
		backend.deviceContext.vkPhysicalDevice = physical;
		backend.deviceContext.vkDeviceProcAddr = vkGetDeviceProcAddr;

		ffxCreateContextDescUpscale cd {};
		cd.header.type    = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		cd.header.pNext   = &backend.header;
		cd.flags          = lay.flags;
		cd.maxRenderSize  = {lay.r[kColor].w, lay.r[kColor].h};
		cd.maxUpscaleSize = {lay.r[kOutput].w, lay.r[kOutput].h};

		const double t0 = HlxNow();
		unsigned     st = ffx_create(&ctx, &cd.header, nullptr);
		if (st != 0) {
			backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED;
			ctx                 = nullptr;
			st                  = ffx_create(&ctx, &cd.header, nullptr);
		}
		printf("HLX_SERVER create status=%u flags=0x%x max_render=%ux%u output=%ux%u ms=%.1f (vk)\n", st, lay.flags,
		       cd.maxRenderSize.width, cd.maxRenderSize.height, cd.maxUpscaleSize.width, cd.maxUpscaleSize.height, HlxNow() - t0);
		if (st != 0) {
			ctx = nullptr;
			return st;
		}
		if (ffx_query) {
			ffxQueryGetProviderVersion pv {};
			pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
			if (ffx_query(&ctx, &pv.header) == 0 && pv.versionName) printf("HLX_SERVER provider %s (vk)\n", pv.versionName);
			FfxApiEffectMemoryUsage              mu {};
			ffxQueryDescUpscaleGetGPUMemoryUsage qm {};
			qm.header.type            = FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE;
			qm.gpuMemoryUsageUpscaler = &mu;
			if (ffx_query(&ctx, &qm.header) == 0) printf("HLX_SERVER memory total=%.1f MiB\n", mu.totalUsageInBytes / 1048576.0);
			ffxQueryDescUpscaleGetResourceRequirements qr {};
			qr.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS;
			const uint32_t qst = ffx_query(&ctx, &qr.header);
			if (qst == 0)
				printf("HLX_SERVER resources required=0x%llx optional=0x%llx (vk)\n",
				       (unsigned long long)qr.required_resources, (unsigned long long)qr.optional_resources);
			else
				printf("HLX_SERVER resources query status=%u (vk)\n", (unsigned)qst);
		}
		fflush(stdout);
		return 0;
	};

	auto drop_fsr4 = [&]() {
		if (ctx != nullptr && ffx_destroy != nullptr) {
			vkQueueWaitIdle(queue);
			ffx_destroy(&ctx, nullptr);
			ctx = nullptr;
			printf("HLX_SERVER FSR 4 VK context destroyed (DLSS in use)\n");
			fflush(stdout);
		}
	};

	auto drop_dlss = [&]() {
#ifndef HLX_FSR_ONLY
		if (dlss_vk.handle != nullptr) {
			vkQueueWaitIdle(queue);
			dlss_vk.Release();
			printf("HLX_SERVER DLSS VK feature released (FSR 4 in use)\n");
			fflush(stdout);
		}
#endif
	};

	FfxApiResourceDescription rdesc[kRegions] {};
	for (uint32_t i = 0; i < lay.count; i++) {
		rdesc[i] = ffxApiGetImageResourceDescriptionVK(imgs[i], img_cis[i], 0);
	}

	static const bool prewarm = [] {
		const char* v = getenv("KYTY_HLX_PREWARM");
		return v == nullptr || v[0] != '0';
	}();
	if (prewarm) {
		if (want_dlss_e && dlss_path) {
#ifndef HLX_FSR_ONLY
			const double t0 = HlxNow();
			if (dlss_vk.Load(dlss_path, preloaded_dlss, dlss_appdata ? dlss_appdata : "C:\\", instance, physical, device, gipa,
			                 vkGetDeviceProcAddr)) {
				CheckVk(vkResetCommandPool(device, cmd_pool[0], 0), "dlss prewarm reset");
				VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
				bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
				CheckVk(vkBeginCommandBuffer(cmd_buf[0], &bi), "dlss prewarm begin");
				const int r = dlss_vk.Ensure(cmd_buf[0], lay.r[kColor].w, lay.r[kColor].h, lay.r[kOutput].w, lay.r[kOutput].h, lay.flags);
				CheckVk(vkEndCommandBuffer(cmd_buf[0]), "dlss prewarm end");
				VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
				si.commandBufferCount = 1;
				si.pCommandBuffers    = &cmd_buf[0];
				CheckVk(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE), "dlss prewarm submit");
				CheckVk(vkQueueWaitIdle(queue), "dlss prewarm wait");
				printf("HLX_SERVER prewarm dlss_vk status=0x%x ms=%.1f\n", r, HlxNow() - t0);
			}
#endif
		} else if (!want_dlss_e) {
			(void)ensure_fsr4();
		}
	}

	const bool        want_submitted = (lay.pad & kLayoutWantSubmitted) != 0;
	if (want_submitted) printf("HLX_SERVER early release: a note after each submission\n");
	float             last_gpu = 0.0f;
	float             last_hlx = 0.0f;
	const double      ts_to_ms = dev_props.limits.timestampPeriod * 1e-6;

	auto record_frame = [&](const Frame& f, ssize_t got, uint64_t frame_idx, bool sample_ts) -> unsigned {
		const uint32_t  slot = (uint32_t)(frame_idx & 1u);
		VkCommandBuffer cb   = cmd_buf[slot];
		CheckVk(vkResetCommandPool(device, cmd_pool[slot], 0), "reset pool");
		VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		CheckVk(vkBeginCommandBuffer(cb, &bi), "begin cb");

		if (sample_ts) {
			vkCmdResetQueryPool(cb, qpool, 0, 2);
			vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
		}

		VkImageMemoryBarrier pre[kRegions] {};
		uint32_t             pre_n = 0;
		for (uint32_t i = 0; i < lay.count; i++) {
			if ((i == kReactive || i == kComposition) && lay.At(i).w <= 1) continue;
			auto& b                       = pre[pre_n++];
			b.sType                       = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			b.srcAccessMask               = VK_ACCESS_MEMORY_WRITE_BIT;
			b.dstAccessMask               = (i == kOutput) ? (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT) : VK_ACCESS_SHADER_READ_BIT;
			b.oldLayout                   = VK_IMAGE_LAYOUT_GENERAL;
			b.newLayout                   = (i == kOutput) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			b.srcQueueFamilyIndex         = VK_QUEUE_FAMILY_IGNORED;
			b.dstQueueFamilyIndex         = VK_QUEUE_FAMILY_IGNORED;
			b.image                       = imgs[i];
			b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			b.subresourceRange.levelCount = 1;
			b.subresourceRange.layerCount = 1;
		}
		vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
		                     0, nullptr, 0, nullptr, pre_n, pre);

		unsigned st = 0;
		if (lay.magic == HlxWire::kSeven && f.backend != 0) {
			st = 3u; // No seven-region NGX contract.
		} else if (f.backend == 1) {
			drop_fsr4();
#ifndef HLX_FSR_ONLY
			st = (dlss_path && dlss_vk.Load(dlss_path, preloaded_dlss, dlss_appdata ? dlss_appdata : "C:\\", instance, physical,
			                                device, gipa, vkGetDeviceProcAddr))
			         ? (dlss_vk.Evaluate(cb, ngx_res, f.rw, f.rh, f.ow, f.oh, f.jitter, f.mv_scale, f.pre_exposure, f.frame_ms,
			                             f.reset != 0, lay.flags, got == (ssize_t)sizeof(f) && f.sharpen != 0 ? f.sharpness : 0.0f) ==
			                    NVSDK_NGX_Result_Success
			                ? 0u
			                : 2u)
			         : 3u;
#else
			st = 3u; // unsupported backend, also on a live switch
#endif
		} else {
			drop_dlss();
			st = ensure_fsr4();
			if (st == 0) {
				ffxDispatchDescUpscale d {};
				d.flags = HlxDispatchFlags(lay.flags);
				d.header.type   = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
				d.commandList   = cb;
				d.color         = ffxApiGetResourceVK(reinterpret_cast<void*>(imgs[kColor]), rdesc[kColor], FFX_API_RESOURCE_STATE_COMPUTE_READ);
				d.depth         = ffxApiGetResourceVK(reinterpret_cast<void*>(imgs[kDepth]), rdesc[kDepth], FFX_API_RESOURCE_STATE_COMPUTE_READ);
				d.motionVectors = ffxApiGetResourceVK(reinterpret_cast<void*>(imgs[kMotion]), rdesc[kMotion], FFX_API_RESOURCE_STATE_COMPUTE_READ);
				if (lay.magic == HlxWire::kSeven)
					d.exposure = ffxApiGetResourceVK(reinterpret_cast<void*>(imgs[kExposure]), rdesc[kExposure], FFX_API_RESOURCE_STATE_COMPUTE_READ);
				if (lay.r[kReactive].w > 1)
					d.reactive = ffxApiGetResourceVK(reinterpret_cast<void*>(imgs[kReactive]), rdesc[kReactive], FFX_API_RESOURCE_STATE_COMPUTE_READ);
				if (lay.r[kComposition].w > 1)
					d.transparencyAndComposition = ffxApiGetResourceVK(reinterpret_cast<void*>(imgs[kComposition]), rdesc[kComposition], FFX_API_RESOURCE_STATE_COMPUTE_READ);
				d.output            = ffxApiGetResourceVK(reinterpret_cast<void*>(imgs[kOutput]), rdesc[kOutput], FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
				d.jitterOffset      = {f.jitter[0], f.jitter[1]};
				d.motionVectorScale = {f.mv_scale[0], f.mv_scale[1]};
				d.renderSize        = {f.rw, f.rh};
				d.upscaleSize       = {f.ow, f.oh};
				d.frameTimeDelta    = f.frame_ms;
				d.preExposure       = f.pre_exposure > 0 ? f.pre_exposure : 1.0f;
				d.reset             = f.reset != 0;

				static const bool title_camera = [] {
					const char* v = getenv("KYTY_HLX_TITLE_CAMERA");
					return v == nullptr || v[0] != '0';
				}();
				const bool cam = title_camera && got == (ssize_t)sizeof(f) && std::isfinite(f.camera_near) && std::isfinite(f.camera_far) &&
				                 f.camera_near > 0 && f.camera_far > 0 && f.fov_y > 0 && f.fov_y < 3.14159f;
				d.cameraNear              = cam ? f.camera_near : 1e30f;
				d.cameraFar               = cam ? f.camera_far : 0.1f;
				d.cameraFovAngleVertical  = cam ? f.fov_y : 1.0f;
				d.viewSpaceToMetersFactor = cam && std::isfinite(f.meters_per_unit) && f.meters_per_unit > 0 ? f.meters_per_unit : 1.0f;
				d.enableSharpening        = got == (ssize_t)sizeof(f) && f.sharpen != 0 && f.sharpness >= 0 && f.sharpness <= 1;
				d.sharpness               = d.enableSharpening ? f.sharpness : 0.0f;
				static bool told = false;
				if (!told && (told = true))
					printf("HLX_SERVER camera %s near=%g far=%g fov=%g meters=%g sharpen=%u sharpness=%g\n", cam ? "title" : "default",
					       d.cameraNear, d.cameraFar, d.cameraFovAngleVertical, d.viewSpaceToMetersFactor, d.enableSharpening ? 1u : 0u,
					       d.sharpness);
				st = ffx_dispatch(&ctx, &d.header);
				if (lay.magic == HlxWire::kSeven || frame_idx < 3 || frame_idx % 300 == 0) HlxTraceDispatch(f.id, d, lay.flags, st);
			}
		}

		VkImageMemoryBarrier post[kRegions] {};
		uint32_t             post_n = 0;
		for (uint32_t i = 0; i < lay.count; i++) {
			if ((i == kReactive || i == kComposition) && lay.At(i).w <= 1) continue;
			auto& b                       = post[post_n++];
			b.sType                       = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			b.srcAccessMask               = (i == kOutput) ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT;
			b.dstAccessMask               = (i == kOutput) ? VK_ACCESS_MEMORY_READ_BIT : VK_ACCESS_MEMORY_WRITE_BIT;
			b.oldLayout                   = (i == kOutput) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			b.newLayout                   = VK_IMAGE_LAYOUT_GENERAL;
			b.srcQueueFamilyIndex         = VK_QUEUE_FAMILY_IGNORED;
			b.dstQueueFamilyIndex         = VK_QUEUE_FAMILY_IGNORED;
			b.image                       = imgs[i];
			b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			b.subresourceRange.levelCount = 1;
			b.subresourceRange.layerCount = 1;
		}
		vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
		                     0, nullptr, 0, nullptr, post_n, post);

		if (sample_ts) {
			vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 1);
		}
		CheckVk(vkEndCommandBuffer(cb), "end cb");
		return st;
	};

	auto execute_and_reply = [&](const Frame& f, unsigned st, uint64_t frame_idx, bool sample_ts, double c0, double c1, double prep_ms,
	                             int wait_fd = -1) -> bool {
		const uint32_t slot = (uint32_t)(frame_idx & 1u);
		// KYTY_HLX_EARLY_START: the title's fence goes into the host semaphore and the job waits for it on the GPU; if the
		// import fails, the fence is waited for here first.
		bool on_host = false;
		if (wait_fd >= 0 && native_start) {
			VkImportSemaphoreFdInfoKHR imp {VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
			imp.semaphore  = native_sem;
			imp.flags      = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
			imp.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
			imp.fd         = wait_fd;
			if (host_sem_imp(native_device, &imp) == VK_SUCCESS) {
				on_host = true; // the semaphore owns the fd now
				wait_fd = -1;
			}
		}
		if (wait_fd >= 0) {
			pollfd pf {wait_fd, POLLIN, 0};
			poll(&pf, 1, 2000);
			close(wait_fd);
		}
		VkResult sr;
		if (native_submit) {
			host_fen_reset(native_device, 1, &native_fence);
			VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
			VkCommandBuffer      ncb   = reinterpret_cast<VkCommandBuffer>(host_of(cmd_buf[slot]));
			VkSubmitInfo         si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
			if (on_host) {
				si.waitSemaphoreCount = 1;
				si.pWaitSemaphores    = &native_sem;
				si.pWaitDstStageMask  = &stage;
			}
			si.commandBufferCount = 1;
			si.pCommandBuffers    = &ncb;
			sr = host_submit(native_queue, 1, &si, native_fence);
		} else {
			CheckVk(vkResetFences(device, 1, &fence), "reset fence");
			VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
			si.commandBufferCount = 1;
			si.pCommandBuffers    = &cmd_buf[slot];
			sr = vkQueueSubmit(queue, 1, &si, fence);
		}
		const double c2       = timing ? HlxNow() : 0.0;
		// KYTY_HLX_EARLY_RELEASE (Layout.pad & kLayoutWantSubmitted): Kyty releases the rest of its frame now, its CS
		// waiting in the kernel for this job's fence on the shared output image; Done still follows.
		if (sr == VK_SUCCESS && want_submitted) {
			Submitted sub {kSubmittedMagic, (lay.pad & kLayoutEarlyStart) != 0 ? 2 : 0, f.id}; // status bit 1: takes kGoFenceMagic
			ssize_t   ss;
			do {
				ss = send(conn, &sub, sizeof(sub), MSG_NOSIGNAL);
			} while (ss < 0 && errno == EINTR);
		}
		// (2 s when the job also waits for the title's fence: the title's GPU work up to the boundary comes first)
		const uint64_t wait_ns = on_host ? 2000000000ULL : 500000000ULL;
		VkResult       wr      = sr != VK_SUCCESS ? sr
		                       : native_submit    ? host_fen_wait(native_device, 1, &native_fence, VK_TRUE, wait_ns)
		                                          : vkWaitForFences(device, 1, &fence, VK_TRUE, wait_ns);
		const double c3       = timing ? HlxNow() : 0.0;

		Done done {kDoneMagic, (st == 0 && wr == VK_SUCCESS) ? 0 : -1, f.id, last_gpu, last_hlx, 0, 0};
		if (sample_ts && done.status == 0) {
			uint64_t ts[2] {};
			if (vkGetQueryPoolResults(device, qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
				last_gpu          = (float)((ts[1] - ts[0]) * ts_to_ms);
				last_hlx          = last_gpu;
				done.gpu_ms_total = last_gpu;
				done.gpu_ms_hlx   = last_hlx;
				done.gpu_ts_begin = ts[0]; // Kyty splits its stall with these (same clock as its stall stamps)
				done.gpu_ts_end   = ts[1];
			}
		}
		if (timing) {
			done.cpu_ms = (float)(HlxNow() - c0);
			static double   sum[6] {};
			static unsigned n = 0;
			sum[0] += c1 - c0, sum[1] += c2 - c1, sum[2] += c3 - c2 - done.gpu_ms_total, sum[3] += done.cpu_ms - (c3 - c0),
			    sum[4] += done.gpu_ms_total, sum[5] += prep_ms;
			if (++n % 120 == 0) {
				printf("HLX_SERVER timing prep=%.3f record=%.3f submit=%.3f wake=%.3f after=%.3f gpu=%.3f ms\n", sum[5] / n, sum[0] / n,
				       sum[1] / n, sum[2] / n, sum[3] / n, sum[4] / n);
				for (double& x: sum) x = 0;
				n = 0;
			}
		}
		ssize_t sent;
		do {
			sent = send(conn, &done, sizeof(done), MSG_NOSIGNAL);
		} while (sent < 0 && errno == EINTR);
		if (sent != (ssize_t)sizeof(done)) return false;
		if ((qpool && (frame_idx < 4 || frame_idx % 600 == 0)) || done.status != 0)
			printf("HLX_SERVER frame id=%llu backend=%s status=%d dispatch=%u render=%ux%u output=%ux%u gpu_total=%.3f gpu_hlx=%.3f cpu=%.3f reset=%u%s\n",
			       (unsigned long long)f.id, f.backend == 1 ? "dlss_e_vk" : "fsr4_vk", done.status, st, f.rw, f.rh, f.ow, f.oh,
			       done.gpu_ms_total, done.gpu_ms_hlx, done.cpu_ms, f.reset, prep_ms > 0.0 ? " (prerecorded)" : "");
		return done.status == 0;
	};

	// KYTY_HLX_RT=1: the frame loop (recv Go -> submit -> fence -> Done) runs SCHED_FIFO 15, as Kyty's hand-off worker
	// does, so a game whose threads are real time cannot delay the helper's wake-ups. Set after the setup, which may be
	// long, and with SCHED_RESET_ON_FORK. Needs RLIMIT_RTPRIO (inherited from Kyty).
	if (const char* rt = getenv("KYTY_HLX_RT"); rt != nullptr && strcmp(rt, "1") == 0) {
		struct sched_param sp {};
		sp.sched_priority = 15;
		const int r       = sched_setscheduler(0, SCHED_FIFO | 0x40000000 /* SCHED_RESET_ON_FORK */, &sp);
		printf("HLX_SERVER KYTY_HLX_RT: frame loop %s\n", r == 0 ? "SCHED_FIFO 15" : strerror(errno));
	}
	bool     prepared       = false;
	uint64_t prep_id        = 0;
	Frame    prep_f {};
	unsigned prep_st        = 0;
	bool     prep_sample_ts = false;
	double   prep_record_ms = 0.0;
	uint64_t frames         = 0;
	for (;;) {
		union {
			Frame f;
			GoMsg g;
		} msg {};
		ssize_t got;
		int     msg_fd = -1;
		{
			iovec  iov {&msg, sizeof(msg)};
			char   ctl[CMSG_SPACE(sizeof(int))] {};
			msghdr mh {};
			mh.msg_iov        = &iov;
			mh.msg_iovlen     = 1;
			mh.msg_control    = ctl;
			mh.msg_controllen = sizeof(ctl);
			do {
				got = recvmsg(conn, &mh, MSG_CMSG_CLOEXEC);
			} while (got < 0 && errno == EINTR);
			if (got > 0) {
				if (cmsghdr* c = CMSG_FIRSTHDR(&mh); c != nullptr && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(int))) {
					memcpy(&msg_fd, CMSG_DATA(c), sizeof(int));
				}
			}
		}
		if (got == 0) break;
		if (got == (ssize_t)sizeof(GoMsg) && msg.g.magic == kGoFenceMagic) {
			// KYTY_HLX_EARLY_START: the prepared job goes now, waiting for the title's fence (msg_fd).
			const double c0 = timing ? HlxNow() : 0.0;
			if (!prepared || msg.g.id != prep_id || msg_fd < 0) {
				if (msg_fd >= 0) close(msg_fd);
				prepared = false;
				Done bad {kDoneMagic, -1, msg.g.id, last_gpu, last_hlx, 0, 0};
				send(conn, &bad, sizeof(bad), MSG_NOSIGNAL);
				continue;
			}
			prepared = false;
			if (!execute_and_reply(prep_f, prep_st, frames, prep_sample_ts, c0, c0, prep_record_ms, msg_fd)) break;
			frames++;
			continue;
		}
		if (msg_fd >= 0) close(msg_fd); // (no other message carries one)
		if (got == (ssize_t)sizeof(GoMsg) && msg.g.magic == kGoMagic) {
			if (msg.g.cancel != 0) {
				if (prepared && msg.g.id == prep_id) prepared = false;
				continue;
			}
			const double c0 = timing ? HlxNow() : 0.0;
			if (!prepared || msg.g.id != prep_id) {
				prepared = false;
				Done bad {kDoneMagic, -1, msg.g.id, last_gpu, last_hlx, 0, 0};
				send(conn, &bad, sizeof(bad), MSG_NOSIGNAL);
				continue;
			}
			prepared = false;
			if (!execute_and_reply(prep_f, prep_st, frames, prep_sample_ts, c0, c0, prep_record_ms)) break;
			frames++;
			continue;
		}
		if ((got != (ssize_t)sizeof(Frame) && got != (ssize_t)kFrameV1) ||
		    (msg.f.magic != kFrameMagic && msg.f.magic != kPrepMagic)) {
			printf("HLX_SERVER bad frame message got=%zd magic=0x%x errno=%d\n", got, msg.f.magic, errno);
			break;
		}
		const bool sample_ts = qpool && (timing || frames < 4 || frames % 30 == 0);
		if (msg.f.magic == kPrepMagic) {
			const double p0 = timing ? HlxNow() : 0.0;
			prep_f          = msg.f;
			prep_id         = msg.f.id;
			prep_sample_ts  = sample_ts;
			prep_st         = record_frame(prep_f, got, frames, sample_ts);
			prep_record_ms  = timing ? HlxNow() - p0 : 0.0;
			prepared        = true;
			continue;
		}
		prepared        = false;
		const double c0 = timing ? HlxNow() : 0.0;
		unsigned     st = record_frame(msg.f, got, frames, sample_ts);
		const double c1 = timing ? HlxNow() : 0.0;
		if (!execute_and_reply(msg.f, st, frames, sample_ts, c0, c1, 0.0)) break;
		frames++;
	}
	if (qpool && vkDeviceWaitIdle(device) == VK_SUCCESS) vkDestroyQueryPool(device, qpool, nullptr);
	printf("HLX_SERVER exit frames=%llu (vk)\n", (unsigned long long)frames);
	return 0;
}

int main(int argc, char** argv) {
	setvbuf(stdout, nullptr, _IONBF, 0);
	unsetenv("ENABLE_GAMESCOPE_WSI");
	unsetenv("GAMESCOPE_LIMITER_FILE");
	unsetenv("GAMESCOPE_WAYLAND_DISPLAY");
	unsetenv("vk_xwayland_wait_ready");
	setenv("DISABLE_GAMESCOPE_WSI", "1", 1);
	SetEnvironmentVariableA("ENABLE_GAMESCOPE_WSI", nullptr);
	SetEnvironmentVariableA("GAMESCOPE_LIMITER_FILE", nullptr);
	SetEnvironmentVariableA("GAMESCOPE_WAYLAND_DISPLAY", nullptr);
	SetEnvironmentVariableA("vk_xwayland_wait_ready", nullptr);
	SetEnvironmentVariableA("DISABLE_GAMESCOPE_WSI", "1");
	RunAtTopClock();

	const char* sock_path = getenv("KYTY_HLX_SOCKET");
	if ((argc != 2 && argc != 3) || !sock_path) {
		printf("usage: KYTY_HLX_SOCKET=/path hlx_server.exe.so <HLX FSR 4 DLL> [<HLX DLSS DLL>]\n");
		return 1;
	}
	const char*       fsr4_path    = argv[1];
	const char*       dlss_path    = argc == 3 ? argv[2] : nullptr;
	const char*       dlss_appdata = getenv("KYTY_HLX_NGX_DIR");
	const std::string vk_dll_path  = ResolveVkDllPath(fsr4_path);

	using WineVersionFn = const char* (*)();
	auto        wine_version = (WineVersionFn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version");
	const char* version      = wine_version ? wine_version() : "";
	if (std::strncmp(version, "11.0", 4) != 0 || (version[4] != '\0' && version[4] != ' ' && version[4] != '-')) {
		printf("HLX_SERVER FAIL unvalidated Wine %s (needs 11.0 for the FD shim)\n", version);
		return 10;
	}

	const char* upscaler_env   = getenv("KYTY_UPSCALER");
	const bool  want_dlss_e    = upscaler_env != nullptr && strcmp(upscaler_env, "hlx_dlss_e") == 0;
#ifdef HLX_FSR_ONLY
	if (want_dlss_e) {
		fprintf(stderr, "HLX_SERVER FSR-only build cannot run DLSS\n");
		return 2;
	}
#endif
	const char* force_env      = getenv("KYTY_HLX_BACKEND");
	if (const char* e = getenv("KYTYPS5_HLX_BACKEND"); e != nullptr && e[0] != '\0') force_env = e; // survives the launcher's KYTY_* scrub
	bool        use_vulkan     = (force_env == nullptr || strcmp(force_env, "d3d12") != 0);
	HMODULE     preloaded_dlss = nullptr;
	// HLX DLSS Model E picks HelixSR's kernels by the scale, once the layout is known (a helper serves one layout):
	// at 1.5x and more (Quality, Balanced, Performance) its D3D12 kernels through vkd3d-proton are 0.8-1.1 ms faster
	// than its Vulkan ones on BC-250 (1080p -> 4K 3.09 vs 4.01 ms, 1440p -> 4K 3.39 vs 4.42); below 1.5x (Ultra
	// Quality, native) the Vulkan kernels are 0.1-0.5 ms faster (1656p -> 4K 5.09 vs 5.40). Same DLL; memory about even
	// (GTT +20-60 MiB, process RAM -30 MiB). The GPU-side hand-off (early start and release) works on both, through
	// vkd3d-proton's queue interop on D3D12. Needs the bundled d3d12/dxgi next to the helper.
	// KYTY_HLX_BACKEND=vulkan|d3d12 forces one. HLX FSR 4 stays on Vulkan (3.6 ms vs 5.0 on D3D12 direct).
	bool dlss_auto = false;
	if (want_dlss_e && force_env == nullptr) {
		char self[MAX_PATH] {};
		const DWORD n = GetModuleFileNameA(nullptr, self, MAX_PATH);
		std::string dir(self, n);
		dir = dir.substr(0, dir.find_last_of("\\/") + 1);
		const bool bundled = FileExistsWin((dir + "d3d12.dll").c_str()) && FileExistsWin((dir + "d3d12core.dll").c_str()) &&
		                     FileExistsWin((dir + "dxgi.dll").c_str());
		dlss_auto = bundled;
		if (bundled) use_vulkan = false; // decided at the layout
		else printf("HLX_SERVER DLSS E route: vulkan kernels (no bundled d3d12/dxgi)\n");
	}

	auto prepare_vulkan = [&]() {
		if (want_dlss_e) {
#ifndef HLX_FSR_ONLY
			if (dlss_path && FileExistsWin(dlss_path)) {
				preloaded_dlss = LoadLibraryA(dlss_path);
				if (!preloaded_dlss) {
					printf("HLX_SERVER LoadLibrary(%s) failed err=%lu; falling back to D3D12\n", dlss_path, GetLastError());
					use_vulkan = false;
				} else if (!HlxDlssVk::ProbeVulkanReady(preloaded_dlss)) {
					printf("HLX_SERVER helixsr.dll has no Vulkan SPIR-V kernels; falling back to D3D12\n");
					use_vulkan = false;
				}
			} else {
				use_vulkan = false;
			}
#endif
		} else {
			if (!FileExistsWin(vk_dll_path.c_str())) {
				printf("HLX_SERVER %s missing; falling back to D3D12\n", vk_dll_path.c_str());
				use_vulkan = false;
			}
		}
	};
	if (use_vulkan) prepare_vulkan();

	int srv = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	unlink(sock_path);
	sockaddr_un sa {};
	sa.sun_family = AF_UNIX;
	strncpy(sa.sun_path, sock_path, sizeof(sa.sun_path) - 1);
	if (bind(srv, (sockaddr*)&sa, sizeof(sa)) != 0 || listen(srv, 1) != 0) {
		perror("HLX_SERVER bind");
		return 2;
	}
	printf("HLX_SERVER listening %s (mode=%s upscaler=%s)\n", sock_path, dlss_auto ? "auto" : use_vulkan ? "vulkan" : "d3d12",
	       want_dlss_e ? "hlx_dlss_e" : "hlx_fsr4");
	int conn;
	do {
		conn = accept(srv, nullptr, nullptr);
	} while (conn < 0 && errno == EINTR);
	close(srv);
	unlink(sock_path);
	if (conn < 0) return 3;

	Layout  lay {};
	ssize_t got_lay;
	do {
		got_lay = recv(conn, &lay, sizeof(lay), MSG_TRUNC);
	} while (got_lay < 0 && errno == EINTR);
	if (got_lay < 0 || !lay.Valid(static_cast<size_t>(got_lay))) {
		printf("HLX_SERVER FAIL layout\n");
		return 4;
	}
	for (uint32_t i = 0; i < lay.count; i++)
		printf("HLX_SERVER region %u offset=%llu %ux%u pitch=%u format=%u bpp=%u\n", i, (unsigned long long)lay.At(i).offset,
		       lay.At(i).w, lay.At(i).h, lay.At(i).pitch, lay.At(i).format, lay.At(i).bpp);

	if (dlss_auto) {
		const WireRegion& c = lay.r[kColor];
		const WireRegion& o = lay.r[kOutput];
		// The color region is the largest render size. GTA VI, ASTRO BOT, Ghost of Yotei and Demon's Souls render at it.
		// Without KYTY_UPSCALER_FIT a dynamic-resolution title (0x40) gets the output size as its capacity: Marvel's
		// Wolverine announces 4K -> 4K and renders 792p-1440p, all 1.5x+. With FIT (inherited from Kyty) the layout is the
		// job's own size, so a colour region equal to the output is a real 1.0x job (Demon's Souls 1440p -> 1440p).
		const char* fit_env = getenv("KYTY_UPSCALER_FIT");
		const bool  fit_on  = fit_env != nullptr && fit_env[0] != '\0' && fit_env[0] != '0';
		const bool scaled  = c.w > 0 && c.h > 0 && uint64_t(o.w) * 100 >= uint64_t(c.w) * 149 && uint64_t(o.h) * 100 >= uint64_t(c.h) * 149;
		const bool unknown = !fit_on && (lay.flags & 0x40u) != 0 && c.w == o.w && c.h == o.h;
		use_vulkan         = !(scaled || unknown);
		if (use_vulkan) prepare_vulkan();
		printf("HLX_SERVER DLSS E route: %s (%ux%u -> %ux%u, %.2fx%s)\n", use_vulkan ? "vulkan kernels" : "d3d12 kernels", c.w, c.h, o.w,
		       o.h, c.h ? double(o.h) / double(c.h) : 0.0, unknown ? ", dynamic resolution up to the output size" : "");
	}
	if (use_vulkan) {
		return RunVulkan(conn, lay, vk_dll_path, dlss_path, preloaded_dlss, dlss_appdata, want_dlss_e);
	}
	return RunD3D12Fallback(conn, lay, fsr4_path, dlss_path, preloaded_dlss, dlss_appdata);
}
