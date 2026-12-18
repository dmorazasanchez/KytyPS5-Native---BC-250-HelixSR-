// SPDX-License-Identifier: MIT
// Lazy D3D12 fallback translation unit for hlx_server.exe.so.
// d3d12.dll and dxgi.dll are loaded dynamically via LoadLibraryA ONLY when RunD3D12Fallback() is invoked.
#define INITGUID
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <d3d12.h>
#include <dx12/ffx_api_dx12.h>
#include <dxgi1_6.h>
#include <ffx_upscale.h>
#include <windows.h>

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <sched.h>
#include <sys/socket.h>
#include <vector>

#ifndef HLX_FSR_ONLY
#include "hlx_dlss_ngx.h"
#endif
#include "hlx_wire.h"
#include "hlx_ffx.h"

using CreateFn   = ffxReturnCode_t(__attribute__((ms_abi)) *)(ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
using DispatchFn = ffxReturnCode_t(__attribute__((ms_abi)) *)(ffxContext*, const ffxDispatchDescHeader*);
using QueryFn    = ffxReturnCode_t(__attribute__((ms_abi)) *)(ffxContext*, ffxQueryDescHeader*);
using DestroyFn  = ffxReturnCode_t(__attribute__((ms_abi)) *)(ffxContext*, const ffxAllocationCallbacks*);

static void CheckHr(HRESULT h, const char* what) {
	if (FAILED(h)) {
		printf("HLX_SERVER FAIL %s hr=%08lx\n", what, (unsigned long)h);
		fflush(stdout);
		exit(2);
	}
}
static void CheckVkF(VkResult r, const char* what) {
	if (r != VK_SUCCESS) {
		printf("HLX_SERVER FAIL vulkan %s %d\n", what, (int)r);
		fflush(stdout);
		exit(3);
	}
}
static DXGI_FORMAT Gfx10ToDxgi(uint32_t gfx10) {
	switch (gfx10) {
		case 1: return DXGI_FORMAT_R8_UNORM;
		case 13: return DXGI_FORMAT_R16_FLOAT;
		case 22: return DXGI_FORMAT_R32_FLOAT;
		case 29: return DXGI_FORMAT_R16G16_FLOAT;
		case 36: return DXGI_FORMAT_R11G11B10_FLOAT;
		case 71: return DXGI_FORMAT_R16G16B16A16_FLOAT;
		default: return DXGI_FORMAT_UNKNOWN;
	}
}
static VkFormat Gfx10ToVkF(uint32_t gfx10) {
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

struct WineVkInterop {
	HMODULE                          lib {};
	PFN_vkGetInstanceProcAddr        gipa {};
	VkInstance                       instance {};
	VkPhysicalDevice                 physical {};
	VkDevice                         device {};
	VkPhysicalDeviceMemoryProperties props {};
#define VKF(X)                                                                                                         \
	X(vkCreateInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties)                                \
	X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice)              \
	X(vkCreateImage) X(vkGetImageMemoryRequirements) X(vkGetMemoryWin32HandlePropertiesKHR) X(vkAllocateMemory)      \
	X(vkBindImageMemory)
#define DECL(n) PFN_##n n {};
	VKF(DECL)
#undef DECL
	bool Init() {
		lib = LoadLibraryA("vulkan-1.dll");
		if (!lib) return false;
		gipa             = (PFN_vkGetInstanceProcAddr)GetProcAddress(lib, "vkGetInstanceProcAddr");
		vkCreateInstance = (PFN_vkCreateInstance)gipa(nullptr, "vkCreateInstance");
		VkApplicationInfo app {VK_STRUCTURE_TYPE_APPLICATION_INFO};
		app.apiVersion = VK_API_VERSION_1_2;
		VkInstanceCreateInfo ci {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
		ci.pApplicationInfo = &app;
		CheckVkF(vkCreateInstance(&ci, nullptr, &instance), "d3d12-vk instance");
#define LOAD(n) n = (PFN_##n)gipa(instance, #n);
		VKF(LOAD)
#undef LOAD
		uint32_t n = 0;
		vkEnumeratePhysicalDevices(instance, &n, nullptr);
		std::vector<VkPhysicalDevice> devs(n);
		vkEnumeratePhysicalDevices(instance, &n, devs.data());
		for (auto d: devs) {
			VkPhysicalDeviceProperties p {};
			vkGetPhysicalDeviceProperties(d, &p);
			if (p.vendorID == 0x1002 && p.deviceID == 0x13fe) physical = d;
		}
		if (!physical) return false;
		vkGetPhysicalDeviceMemoryProperties(physical, &props);
		float                   prio = 1;
		VkDeviceQueueCreateInfo qi {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
		qi.queueCount       = 1;
		qi.pQueuePriorities = &prio;
		const char*        ext[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME};
		VkDeviceCreateInfo dc {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
		dc.queueCreateInfoCount    = 1;
		dc.pQueueCreateInfos       = &qi;
		dc.enabledExtensionCount   = 1;
		dc.ppEnabledExtensionNames = ext;
		CheckVkF(vkCreateDevice(physical, &dc, nullptr, &device), "d3d12-vk device");
		auto gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
#define LOADD(n) if (auto f = gdpa(device, #n)) n = (PFN_##n)f;
		LOADD(vkCreateImage) LOADD(vkGetImageMemoryRequirements) LOADD(vkGetMemoryWin32HandlePropertiesKHR)
		LOADD(vkAllocateMemory) LOADD(vkBindImageMemory)
#undef LOADD
		return true;
	}
	int ImportAndExport(HANDLE handle, VkFormat format, uint32_t w, uint32_t h, uint64_t* size) {
		VkExternalMemoryImageCreateInfo ext {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
		ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
		VkImageCreateInfo ic {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		ic.pNext       = &ext;
		ic.imageType   = VK_IMAGE_TYPE_2D;
		ic.format      = format;
		ic.extent      = {w, h, 1};
		ic.mipLevels   = 1;
		ic.arrayLayers = 1;
		ic.samples     = VK_SAMPLE_COUNT_1_BIT;
		ic.tiling      = VK_IMAGE_TILING_OPTIMAL;
		ic.usage       = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
		                 VK_IMAGE_USAGE_STORAGE_BIT;
		VkImage image {};
		CheckVkF(vkCreateImage(device, &ic, nullptr, &image), "d3d12-vk image");
		VkMemoryRequirements req {};
		vkGetImageMemoryRequirements(device, image, &req);
		VkMemoryWin32HandlePropertiesKHR hp {VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
		CheckVkF(vkGetMemoryWin32HandlePropertiesKHR(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, handle, &hp), "handle props");
		VkMemoryDedicatedAllocateInfo dedicated {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
		dedicated.image = image;
		VkExportMemoryAllocateInfo exp {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
		exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
		exp.pNext       = &dedicated;
		VkImportMemoryWin32HandleInfoKHR imp {VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
		imp.pNext      = &exp;
		imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
		imp.handle     = handle;
		uint32_t type  = UINT32_MAX;
		for (uint32_t i = 0; i < props.memoryTypeCount && type == UINT32_MAX; i++)
			if ((req.memoryTypeBits & hp.memoryTypeBits & (1u << i)) != 0 &&
			    (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0)
				type = i;
		VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		ai.pNext           = &imp;
		ai.allocationSize  = req.size;
		ai.memoryTypeIndex = type;
		VkDeviceMemory memory {};
		CheckVkF(vkAllocateMemory(device, &ai, nullptr, &memory), "d3d12-vk import");
		CheckVkF(vkBindImageMemory(device, image, memory, 0), "d3d12-vk bind");
		auto  client        = reinterpret_cast<const uint64_t*>(device);
		auto  native_device = reinterpret_cast<VkDevice>(*reinterpret_cast<const uint64_t*>(client[1]));
		auto  native_memory = *reinterpret_cast<const uint64_t*>(memory);
		void* host          = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
		using HostProc      = void*(__attribute__((sysv_abi))*)(VkDevice, const char*);
		using HostGetFd     = VkResult(__attribute__((sysv_abi))*)(VkDevice, const VkMemoryGetFdInfoKHR*, int*);
		auto  proc          = host ? reinterpret_cast<HostProc>(dlsym(host, "vkGetDeviceProcAddr")) : nullptr;
		auto  get_fd        = proc ? reinterpret_cast<HostGetFd>(proc(native_device, "vkGetMemoryFdKHR")) : nullptr;
		if (!get_fd) return -1;
		VkMemoryGetFdInfoKHR info {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
		info.memory     = reinterpret_cast<VkDeviceMemory>(native_memory);
		info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
		int      fd     = -1;
		VkResult r      = get_fd(native_device, &info, &fd);
		*size           = req.size;
		printf("HLX_SERVER export %ux%u format=%d memory_type=%u size=%llu status=%d fd=%d\n", w, h, format, type,
		       (unsigned long long)req.size, r, fd);
		return r == VK_SUCCESS ? fd : -1;
	}
};

// vkd3d-proton's interop interface (include/vkd3d_device_vkd3d_ext.idl): the Vulkan objects behind a D3D12 device and
// queue, and a lock that flushes the queue's pending submissions to Vulkan and holds vkd3d's own submissions back.
struct ID3D12DXVKInteropDevice : public IUnknown {
	virtual HRESULT STDMETHODCALLTYPE GetDXGIAdapter(REFIID iid, void** object)                                           = 0;
	virtual HRESULT STDMETHODCALLTYPE GetInstanceExtensions(UINT* count, const char** extensions)                        = 0;
	virtual HRESULT STDMETHODCALLTYPE GetDeviceExtensions(UINT* count, const char** extensions)                          = 0;
	virtual HRESULT STDMETHODCALLTYPE GetDeviceFeatures(const VkPhysicalDeviceFeatures2** features)                      = 0;
	virtual HRESULT STDMETHODCALLTYPE GetVulkanHandles(VkInstance* instance, VkPhysicalDevice* physical, VkDevice* device) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetVulkanQueueInfo(ID3D12CommandQueue* queue, VkQueue* vk_queue, UINT32* family)    = 0;
	virtual void STDMETHODCALLTYPE    GetVulkanImageLayout(ID3D12Resource* resource, D3D12_RESOURCE_STATES state, VkImageLayout* layout) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetVulkanResourceInfo(ID3D12Resource* resource, UINT64* handle, UINT64* offset)    = 0;
	virtual HRESULT STDMETHODCALLTYPE LockCommandQueue(ID3D12CommandQueue* queue)                                        = 0;
	virtual HRESULT STDMETHODCALLTYPE UnlockCommandQueue(ID3D12CommandQueue* queue)                                      = 0;
};
static const GUID kIidDxvkInteropDevice = {0x39da4e09, 0xbd1c, 0x4198, {0x9f, 0xae, 0x86, 0xbb, 0xe3, 0xbe, 0x41, 0xfd}};

// The Vulkan helper's GPU-side hand-off, for the D3D12 route (HelixSR DLSS E's D3D12 kernels run ~0.9 ms faster on
// BC-250 than its Vulkan ones):
// - early start: with vkd3d's queue locked, a tiny native job that waits for the title's fence (sync_file imported
//   into a host semaphore) goes onto the same Vulkan queue; the DLL's command list, submitted next by vkd3d, runs
//   after it (one amdgpu context, in order). Falls back to waiting for the fence on the CPU.
// - early release: Flush() returns once vkd3d has handed the DLL's work to Vulkan, so the Submitted note is safe.
struct D3d12NativeSync {
	using HostProc       = void*(__attribute__((sysv_abi))*)(VkDevice, const char*);
	using HostGetQueue   = void(__attribute__((sysv_abi))*)(VkDevice, uint32_t, uint32_t, VkQueue*);
	using HostCreateSem  = VkResult(__attribute__((sysv_abi))*)(VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore*);
	using HostImportSem  = VkResult(__attribute__((sysv_abi))*)(VkDevice, const VkImportSemaphoreFdInfoKHR*);
	using HostCreatePool = VkResult(__attribute__((sysv_abi))*)(VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool*);
	using HostAllocCb    = VkResult(__attribute__((sysv_abi))*)(VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer*);
	using HostBeginCb    = VkResult(__attribute__((sysv_abi))*)(VkCommandBuffer, const VkCommandBufferBeginInfo*);
	using HostEndCb      = VkResult(__attribute__((sysv_abi))*)(VkCommandBuffer);
	using HostBarrier    = void(__attribute__((sysv_abi))*)(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
                                                       uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*, uint32_t,
                                                       const VkImageMemoryBarrier*);
	using HostSubmit     = VkResult(__attribute__((sysv_abi))*)(VkQueue, uint32_t, const VkSubmitInfo*, VkFence);

	ID3D12DXVKInteropDevice* interop = nullptr;
	ID3D12CommandQueue*      queue   = nullptr;
	VkDevice                 device  = VK_NULL_HANDLE; // host handles
	VkQueue                  vk_queue = VK_NULL_HANDLE;
	VkSemaphore              sem     = VK_NULL_HANDLE;
	VkCommandBuffer          cb      = VK_NULL_HANDLE;
	HostImportSem            import_sem = nullptr;
	HostSubmit               submit     = nullptr;
	bool                     can_flush = false, can_start = false;

	static uint64_t HostOf(const void* wrapped) { // winevulkan keeps the host handle first (Proton 11, as in hlx_server.cpp)
		return *reinterpret_cast<const uint64_t*>(reinterpret_cast<const uint64_t*>(wrapped)[1]);
	}
	void Init(ID3D12Device* dev, ID3D12CommandQueue* q) {
		queue = q;
		if (FAILED(dev->QueryInterface(kIidDxvkInteropDevice, reinterpret_cast<void**>(&interop))) || interop == nullptr) {
			printf("HLX_SERVER d3d12 hand-off: no vkd3d-proton interop\n");
			return;
		}
		can_flush = true;
		VkInstance       inst {};
		VkPhysicalDevice phys {};
		VkDevice         pe_dev {};
		VkQueue          pe_queue {};
		UINT32           family = 0;
		if (FAILED(interop->GetVulkanHandles(&inst, &phys, &pe_dev)) || FAILED(interop->GetVulkanQueueInfo(q, &pe_queue, &family)) ||
		    pe_dev == VK_NULL_HANDLE || pe_queue == VK_NULL_HANDLE) {
			printf("HLX_SERVER d3d12 hand-off: no Vulkan handles\n");
			return;
		}
		void* host = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
		auto  gdpa = host ? reinterpret_cast<HostProc>(dlsym(host, "vkGetDeviceProcAddr")) : nullptr;
		if (!gdpa) return;
		device   = reinterpret_cast<VkDevice>(HostOf(pe_dev));
		vk_queue = reinterpret_cast<VkQueue>(HostOf(pe_queue));
		auto get_queue = reinterpret_cast<HostGetQueue>(gdpa(device, "vkGetDeviceQueue"));
		bool queue_ok  = false;
		for (uint32_t i = 0; get_queue && i < 8 && !queue_ok; i++) {
			VkQueue check = VK_NULL_HANDLE;
			get_queue(device, family, i, &check); // (an index past the family's count leaves it null on RADV)
			queue_ok = check == vk_queue;
		}
		auto new_sem  = reinterpret_cast<HostCreateSem>(gdpa(device, "vkCreateSemaphore"));
		import_sem    = reinterpret_cast<HostImportSem>(gdpa(device, "vkImportSemaphoreFdKHR"));
		auto new_pool = reinterpret_cast<HostCreatePool>(gdpa(device, "vkCreateCommandPool"));
		auto alloc_cb = reinterpret_cast<HostAllocCb>(gdpa(device, "vkAllocateCommandBuffers"));
		auto begin_cb = reinterpret_cast<HostBeginCb>(gdpa(device, "vkBeginCommandBuffer"));
		auto end_cb   = reinterpret_cast<HostEndCb>(gdpa(device, "vkEndCommandBuffer"));
		auto barrier  = reinterpret_cast<HostBarrier>(gdpa(device, "vkCmdPipelineBarrier"));
		submit        = reinterpret_cast<HostSubmit>(gdpa(device, "vkQueueSubmit"));
		if (!queue_ok || !new_sem || !import_sem || !new_pool || !alloc_cb || !begin_cb || !end_cb || !barrier || !submit) {
			printf("HLX_SERVER d3d12 hand-off: early start unavailable (queue %d, semaphore fd import %d)\n", queue_ok ? 1 : 0,
			       import_sem ? 1 : 0);
			return;
		}
		VkSemaphoreCreateInfo sci {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		VkCommandPoolCreateInfo pci {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		pci.queueFamilyIndex = family;
		VkCommandPool pool   = VK_NULL_HANDLE;
		if (new_sem(device, &sci, nullptr, &sem) != VK_SUCCESS || new_pool(device, &pci, nullptr, &pool) != VK_SUCCESS) return;
		VkCommandBufferAllocateInfo ai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		ai.commandPool        = pool;
		ai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		ai.commandBufferCount = 1;
		if (alloc_cb(device, &ai, &cb) != VK_SUCCESS) return;
		// A real job (not an empty submit, which RADV may turn into syncobj transfers with nothing on the ring), so the
		// next job on this queue cannot overtake the wait.
		VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		bi.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
		VkMemoryBarrier mb {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
		mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
		mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		if (begin_cb(cb, &bi) != VK_SUCCESS) return;
		barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
		if (end_cb(cb) != VK_SUCCESS) return;
		can_start = true;
	}
	// The DLL's work is in Vulkan's hands (and so in the kernel) once vkd3d's queue lock is taken.
	void Flush() {
		if (!can_flush) return;
		interop->LockCommandQueue(queue);
		interop->UnlockCommandQueue(queue);
	}
	// Takes the fd. True: the next submission on the queue waits for it on the GPU.
	bool GpuWait(int fd) {
		if (!can_start || fd < 0) return false;
		bool ok = false;
		interop->LockCommandQueue(queue);
		VkImportSemaphoreFdInfoKHR imp {VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
		imp.semaphore  = sem;
		imp.flags      = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
		imp.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
		imp.fd         = fd;
		if (import_sem(device, &imp) == VK_SUCCESS) {
			VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
			VkSubmitInfo         si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
			si.waitSemaphoreCount = 1;
			si.pWaitSemaphores    = &sem;
			si.pWaitDstStageMask  = &stage;
			si.commandBufferCount = 1;
			si.pCommandBuffers    = &cb;
			ok                    = submit(vk_queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS;
			if (!ok) can_start = false;
		} else {
			close(fd);
			can_start = false;
		}
		interop->UnlockCommandQueue(queue);
		return ok;
	}
};

int RunD3D12Fallback(int conn, const Layout& lay, const char* fsr4_path, const char* dlss_path,
                     HMODULE preloaded_dlss, const char* dlss_appdata) {
	HMODULE dxgi_lib  = LoadLibraryA("dxgi.dll");
	HMODULE d3d12_lib = LoadLibraryA("d3d12.dll");
	if (!dxgi_lib || !d3d12_lib) {
		printf("HLX_SERVER FAIL LoadLibrary dxgi/d3d12 err=%lu\n", GetLastError());
		return 6;
	}
	using CreateDxgiFn  = decltype(&CreateDXGIFactory1);
	using CreateD3d12Fn = decltype(&D3D12CreateDevice);
	auto create_dxgi    = (CreateDxgiFn)GetProcAddress(dxgi_lib, "CreateDXGIFactory1");
	auto create_d3d12   = (CreateD3d12Fn)GetProcAddress(d3d12_lib, "D3D12CreateDevice");
	if (!create_dxgi || !create_d3d12) return 6;

	IDXGIFactory4* factory = nullptr;
	CheckHr(create_dxgi(IID_PPV_ARGS(&factory)), "factory");
	IDXGIAdapter1* adapter = nullptr;
	for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
		DXGI_ADAPTER_DESC1 d {};
		adapter->GetDesc1(&d);
		if (d.VendorId == 0x1002 && d.DeviceId == 0x13fe) break;
		adapter->Release();
		adapter = nullptr;
	}
	if (!adapter) return 6;
	ID3D12Device* dev = nullptr;
	CheckHr(create_d3d12(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "device");

	static const bool compute_queue = [] {
		const char* v = getenv("KYTYPS5_HLX_QUEUE");
		if (v == nullptr || v[0] == '\0') v = getenv("KYTY_HLX_QUEUE");
		return v != nullptr && strcmp(v, "compute") == 0;
	}();
	const D3D12_COMMAND_LIST_TYPE qtype = compute_queue ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_DIRECT;
	ID3D12CommandQueue*           queue = nullptr;
	D3D12_COMMAND_QUEUE_DESC      qd {};
	qd.Type = qtype;
	CheckHr(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
	printf("HLX_SERVER queue %s (backend=d3d12)\n", compute_queue ? "compute" : "direct");
	fflush(stdout);
	const bool      want_submitted = (lay.pad & kLayoutWantSubmitted) != 0;
	const bool      want_start     = (lay.pad & kLayoutEarlyStart) != 0;
	D3d12NativeSync native;
	if (want_submitted || want_start) native.Init(dev, queue);
	if (want_submitted) printf("HLX_SERVER early release: a note after each submission%s\n", native.can_flush ? "" : " (unflushed)");
	if (want_start) {
		printf("HLX_SERVER early start: %s\n", native.can_start ? "the job waits for the title's fence on the GPU"
		                                                         : "host semaphore import unavailable, the fence is waited for on the CPU");
	}

	ID3D12CommandAllocator*    alloc[2] {};
	ID3D12GraphicsCommandList* list = nullptr;
	CheckHr(dev->CreateCommandAllocator(qtype, IID_PPV_ARGS(&alloc[0])), "alloc0");
	CheckHr(dev->CreateCommandAllocator(qtype, IID_PPV_ARGS(&alloc[1])), "alloc1");
	CheckHr(dev->CreateCommandList(0, qtype, alloc[0], nullptr, IID_PPV_ARGS(&list)), "list");
	list->Close();
	ID3D12Fence* fence = nullptr;
	CheckHr(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
	HANDLE event    = CreateEventA(nullptr, FALSE, FALSE, nullptr);
	UINT64 fenceVal = 0;
	UINT64 tsFreq   = 0;
	queue->GetTimestampFrequency(&tsFreq);
	const auto env_on = [](const char* name) {
		const char* value = getenv(name);
		return value != nullptr && value[0] == '1';
	};
	const bool        timing   = env_on("KYTY_HLX_TIMING");
	const char*       log_path = getenv("KYTY_NATIVE_UPSCALER_LOG");
	const bool        want_ts  = timing || env_on("KYTY_NATIVE_UPSCALER_STALL") || (log_path != nullptr && *log_path != '\0');
	ID3D12QueryHeap*  qheap    = nullptr;
	ID3D12Resource*   qbuf     = nullptr;
	D3D12_HEAP_PROPERTIES def {};
	def.Type = D3D12_HEAP_TYPE_DEFAULT;
	if (want_ts) {
		D3D12_QUERY_HEAP_DESC qh {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
		CheckHr(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&qheap)), "qheap");
		D3D12_HEAP_PROPERTIES rb {};
		rb.Type = D3D12_HEAP_TYPE_READBACK;
		D3D12_RESOURCE_DESC qd2 {};
		qd2.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
		qd2.Width            = 64;
		qd2.Height           = 1;
		qd2.DepthOrArraySize = 1;
		qd2.MipLevels        = 1;
		qd2.SampleDesc.Count = 1;
		qd2.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		CheckHr(dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &qd2, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&qbuf)), "qbuf");
	}

	ID3D12Resource* tex[kRegions] {};
	uint32_t        tex_w[kRegions] {};
	int             fds[kRegions] {-1, -1, -1, -1, -1, -1, -1};
	LayoutReply     rep {lay.magic, 0, {}};
	WineVkInterop   vk;
	if (!vk.Init()) return 7;
	for (uint32_t i = 0; i < lay.count; i++) {
		tex_w[i] = lay.At(i).w;
		D3D12_RESOURCE_DESC d {};
		d.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		d.Width            = lay.At(i).w;
		d.Height           = lay.At(i).h;
		d.DepthOrArraySize = 1;
		d.MipLevels        = 1;
		d.Format           = Gfx10ToDxgi(lay.At(i).format);
		d.SampleDesc.Count = 1;
		d.Flags            = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
		if (d.Format == DXGI_FORMAT_UNKNOWN) return 8;
		CheckHr(dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&tex[i])),
		        "shared texture");
		HANDLE h = nullptr;
		CheckHr(dev->CreateSharedHandle(tex[i], nullptr, GENERIC_ALL, nullptr, &h), "shared texture handle");
		fds[i] = vk.ImportAndExport(h, Gfx10ToVkF(lay.At(i).format), lay.At(i).w, lay.At(i).h, &rep.size[i]);
		if (fds[i] < 0) rep.status = -1;
	}
	if (!HlxSendLayoutReply(conn, lay, rep, fds)) return 7;

#ifndef HLX_FSR_ONLY
	HlxDlss    dlss;
#endif
	CreateFn   create   = nullptr;
	DispatchFn dispatch = nullptr;
	QueryFn    query    = nullptr;
	DestroyFn  destroy  = nullptr;
	ffxContext ctx      = nullptr;
	auto load_fsr4 = [&]() -> bool {
		if (create != nullptr) return true;
		HMODULE dll = LoadLibraryA(fsr4_path);
		if (!dll) return false;
		create   = (CreateFn)GetProcAddress(dll, "ffxCreateContext");
		dispatch = (DispatchFn)GetProcAddress(dll, "ffxDispatch");
		query    = (QueryFn)GetProcAddress(dll, "ffxQuery");
		destroy  = (DestroyFn)GetProcAddress(dll, "ffxDestroyContext");
		return create && dispatch;
	};
	auto ensure_fsr4 = [&]() -> unsigned {
		if (ctx != nullptr) return 0;
		if (!load_fsr4()) return 3;
		ffxCreateBackendDX12Desc backend {};
		backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
		backend.device      = dev;
		ffxCreateContextDescUpscale cd {};
		cd.header.type    = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		cd.header.pNext   = &backend.header;
		cd.flags          = lay.flags;
		cd.maxRenderSize  = {lay.r[kColor].w, lay.r[kColor].h};
		cd.maxUpscaleSize = {lay.r[kOutput].w, lay.r[kOutput].h};
		double   t0       = HlxNow();
		unsigned st       = create(&ctx, &cd.header, nullptr);
		printf("HLX_SERVER create status=%u flags=0x%x max_render=%ux%u output=%ux%u ms=%.1f (d3d12)\n", st, lay.flags,
		       cd.maxRenderSize.width, cd.maxRenderSize.height, cd.maxUpscaleSize.width, cd.maxUpscaleSize.height, HlxNow() - t0);
		if (st) {
			ctx = nullptr;
			return st;
		}
		if (query) {
			ffxQueryGetProviderVersion pv {};
			pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
			if (query(&ctx, &pv.header) == 0 && pv.versionName) printf("HLX_SERVER provider %s (d3d12)\n", pv.versionName);
			ffxQueryDescUpscaleGetResourceRequirements qr {};
			qr.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS;
			const uint32_t qst = query(&ctx, &qr.header);
			if (qst == 0)
				printf("HLX_SERVER resources required=0x%llx optional=0x%llx (d3d12)\n",
				       (unsigned long long)qr.required_resources, (unsigned long long)qr.optional_resources);
			else
				printf("HLX_SERVER resources query status=%u (d3d12)\n", (unsigned)qst);
		}
		return 0;
	};
	auto drop_fsr4 = [&]() {
		if (ctx != nullptr && destroy != nullptr) {
			destroy(&ctx, nullptr);
			ctx = nullptr;
		}
	};

	float             last_gpu_total = 0.0f, last_gpu_hlx = 0.0f;
	auto record_frame = [&](const Frame& f, ssize_t got, uint64_t frame_idx, bool sample_ts) -> unsigned {
		ID3D12CommandAllocator* cur_alloc = alloc[frame_idx & 1u];
		cur_alloc->Reset();
		list->Reset(cur_alloc, nullptr);
		if (sample_ts) {
			list->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
		}
		unsigned st = 0;
		if (lay.magic == HlxWire::kSeven && f.backend != 0) {
			st = 3u; // No seven-region NGX contract.
		} else if (f.backend == 1) {
			drop_fsr4();
#ifndef HLX_FSR_ONLY
			st = dlss_path && dlss.Load(dlss_path, preloaded_dlss, dlss_appdata ? dlss_appdata : "C:\\", dev)
			         ? (dlss.Evaluate(list, tex, tex_w, f.rw, f.rh, f.ow, f.oh, f.jitter, f.mv_scale, f.pre_exposure, f.frame_ms,
			                          f.reset != 0, lay.flags, got == (ssize_t)sizeof(f) && f.sharpen != 0 ? f.sharpness : 0.0f) ==
			                    NVSDK_NGX_Result_Success
			                ? 0u
			                : 2u)
			         : 3u;
#else
			st = 3u; // unsupported backend, also on a live switch
#endif
		} else {
#ifndef HLX_FSR_ONLY
			if (dlss.handle != nullptr && dlss.release != nullptr) {
				dlss.release(dlss.handle);
				dlss.handle = nullptr;
				dlss.cw = dlss.ch = dlss.cow = dlss.coh = 0;
			}
#endif
			st = ensure_fsr4();
			if (st == 0) {
				ffxDispatchDescUpscale d {};
				d.flags = HlxDispatchFlags(lay.flags);
				d.header.type                = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
				d.commandList                = list;
				d.color                      = ffxApiGetResourceDX12(tex[kColor]);
				d.depth                      = ffxApiGetResourceDX12(tex[kDepth]);
				d.motionVectors              = ffxApiGetResourceDX12(tex[kMotion]);
				if (lay.magic == HlxWire::kSeven) d.exposure = ffxApiGetResourceDX12(tex[kExposure]);
				if (tex_w[kReactive] > 1) d.reactive = ffxApiGetResourceDX12(tex[kReactive]);
				if (tex_w[kComposition] > 1) d.transparencyAndComposition = ffxApiGetResourceDX12(tex[kComposition]);
				d.output                     = ffxApiGetResourceDX12(tex[kOutput], FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
				d.jitterOffset               = {f.jitter[0], f.jitter[1]};
				d.motionVectorScale          = {f.mv_scale[0], f.mv_scale[1]};
				d.renderSize                 = {f.rw, f.rh};
				d.upscaleSize                = {f.ow, f.oh};
				d.frameTimeDelta             = f.frame_ms;
				d.preExposure                = f.pre_exposure > 0 ? f.pre_exposure : 1.0f;
				d.reset                      = f.reset != 0;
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
				st                        = dispatch(&ctx, &d.header);
				if (lay.magic == HlxWire::kSeven || frame_idx < 3 || frame_idx % 300 == 0) HlxTraceDispatch(f.id, d, lay.flags, st);
			}
		}
		if (sample_ts) {
			list->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
			list->ResolveQueryData(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, qbuf, 0);
		}
		CheckHr(list->Close(), "close");
		return st;
	};
	auto execute_and_reply = [&](const Frame& f, unsigned st, uint64_t frame_idx, bool sample_ts, double c0, double, double prep_ms,
	                             int wait_fd = -1) -> bool {
		const bool had_wait = wait_fd >= 0;
		if (wait_fd >= 0 && !native.GpuWait(wait_fd)) { // (GpuWait owns the fd when it succeeds)
			if (fcntl(wait_fd, F_GETFD) >= 0) {
				pollfd pf {wait_fd, POLLIN, 0};
				poll(&pf, 1, 2000);
				close(wait_fd);
			}
		}
		ID3D12CommandList* lists[] = {list};
		queue->ExecuteCommandLists(1, lists);
		queue->Signal(fence, ++fenceVal);
		if (want_submitted) {
			native.Flush();
			Submitted sub {kSubmittedMagic, want_start && native.can_start ? 2 : 0, f.id}; // status bit 1: takes kGoFenceMagic
			ssize_t   ss;
			do {
				ss = send(conn, &sub, sizeof(sub), MSG_NOSIGNAL);
			} while (ss < 0 && errno == EINTR);
		}
		DWORD wait = WAIT_OBJECT_0;
		if (fence->GetCompletedValue() < fenceVal) {
			fence->SetEventOnCompletion(fenceVal, event);
			wait = WaitForSingleObject(event, had_wait ? 2000 : 500);
		}
		Done done {kDoneMagic, (st == 0 && wait == WAIT_OBJECT_0 && dev->GetDeviceRemovedReason() == S_OK) ? 0 : -1, f.id,
		           last_gpu_total, last_gpu_hlx, 0, 0};
		if (sample_ts && done.status == 0) {
			uint64_t* ts = nullptr;
			if (SUCCEEDED(qbuf->Map(0, nullptr, (void**)&ts))) {
				last_gpu_total    = (float)((ts[1] - ts[0]) * 1000.0 / tsFreq);
				last_gpu_hlx      = last_gpu_total;
				done.gpu_ms_total = last_gpu_total;
				done.gpu_ms_hlx   = last_gpu_hlx;
				if (tsFreq == 100000000ull) { // the raw GPU clock Kyty splits its stall with (BC-250: 100 MHz)
					done.gpu_ts_begin = ts[0];
					done.gpu_ts_end   = ts[1];
				}
				qbuf->Unmap(0, nullptr);
			}
		}
		done.cpu_ms = timing ? (float)(HlxNow() - c0) : 0.0f;
		ssize_t sent;
		do {
			sent = send(conn, &done, sizeof(done), MSG_NOSIGNAL);
		} while (sent < 0 && errno == EINTR);
		if (sent != (ssize_t)sizeof(done)) return false;
		if ((qheap != nullptr && (frame_idx < 4 || frame_idx % 600 == 0)) || done.status != 0)
			printf("HLX_SERVER frame id=%llu backend=%s status=%d dispatch=%u render=%ux%u output=%ux%u gpu_total=%.3f gpu_hlx=%.3f cpu=%.3f reset=%u%s\n",
			       (unsigned long long)f.id, f.backend == 1 ? "dlss_e_dx12" : "fsr4_dx12", done.status, st, f.rw, f.rh, f.ow, f.oh,
			       done.gpu_ms_total, done.gpu_ms_hlx, done.cpu_ms, f.reset, prep_ms > 0.0 ? " (prerecorded)" : "");
		return done.status == 0;
	};
	// KYTY_HLX_RT=1: parity with the Vulkan path (SCHED_FIFO 15 on the frame loop).
	if (env_on("KYTY_HLX_RT")) {
		struct sched_param sp {};
		sp.sched_priority = 15;
		const int r       = sched_setscheduler(0, SCHED_FIFO | 0x40000000 /* SCHED_RESET_ON_FORK */, &sp);
		printf("HLX_SERVER KYTY_HLX_RT (d3d12): frame loop %s\n", r == 0 ? "SCHED_FIFO 15" : strerror(errno));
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
			const double c0 = HlxNow();
			if (!prepared || msg.g.id != prep_id || msg_fd < 0) {
				if (msg_fd >= 0) close(msg_fd);
				prepared = false;
				Done bad {kDoneMagic, -1, msg.g.id, last_gpu_total, last_gpu_hlx, 0, 0};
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
			const double c0 = HlxNow();
			if (!prepared || msg.g.id != prep_id) {
				prepared = false;
				Done bad {kDoneMagic, -1, msg.g.id, last_gpu_total, last_gpu_hlx, 0, 0};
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
			break;
		}
		const bool sample_ts = qheap != nullptr && (timing || frames < 4 || (frames % 30 == 0));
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
	printf("HLX_SERVER exit frames=%llu (d3d12)\n", (unsigned long long)frames);
	return 0;
}
