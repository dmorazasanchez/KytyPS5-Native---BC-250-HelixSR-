#include "libs/hdrCalibrationStore.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandBuffer.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/presentation/openxrHeadset.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/systemOverlay.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window.h"
#include "graphics/presentation/window/windowInternal.h"
#include "graphics/native_gpu/renderNode.h"
#include "graphics/picture/control/makoSwitches.h"
#include "kernel/memory.h"
#include "libs/controller.h"
#include "loader/systemContent.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fmt/format.h>
#include <memory>
#include <string>
#include <vector>
#include <vulkan/vk_platform.h>

// IWYU pragma: no_include <intrin.h>

namespace Libs::Graphics {

struct VulkanExtensions {
	bool enable_validation_layers = false;

	std::vector<const char*>             required_extensions;
	std::vector<vk::ExtensionProperties> available_extensions;
	std::vector<vk::LayerProperties>     available_layers;
};

static constexpr const char* kValidationLayer = "VK_LAYER_KHRONOS_validation";

vk::PhysicalDeviceVulkan11Features WindowContext::RequiredVulkan11Features() noexcept {
	return {.storageBuffer16BitAccess = VK_TRUE};
}

vk::PhysicalDeviceVulkan12Features WindowContext::RequiredVulkan12Features() noexcept {
	return {.samplerMirrorClampToEdge                     = VK_TRUE,
	        .storageBuffer8BitAccess                      = VK_TRUE,
	        .shaderBufferInt64Atomics                     = VK_TRUE,
	        .shaderSampledImageArrayNonUniformIndexing    = VK_TRUE,
	        .shaderStorageBufferArrayNonUniformIndexing   = VK_TRUE,
	        .shaderStorageImageArrayNonUniformIndexing    = VK_TRUE,
	        .descriptorBindingSampledImageUpdateAfterBind = VK_TRUE,
	        .descriptorBindingUpdateUnusedWhilePending    = VK_TRUE,
	        .descriptorBindingPartiallyBound              = VK_TRUE,
	        .timelineSemaphore                            = VK_TRUE,
	        .bufferDeviceAddress                          = VK_TRUE};
}

vk::PhysicalDeviceVulkan13Features WindowContext::RequiredVulkan13Features() noexcept {
	return {.synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE};
}

static bool HasExtension(const std::vector<vk::ExtensionProperties>& extensions, const char* name) {
	return std::any_of(extensions.begin(), extensions.end(),
	                   [name](const auto& ext) { return strcmp(ext.extensionName, name) == 0; });
}

static bool HasExtension(const std::vector<const char*>& extensions, const char* name) {
	return std::any_of(extensions.begin(), extensions.end(),
	                   [name](const char* ext) { return strcmp(ext, name) == 0; });
}

static bool HasLayer(const std::vector<vk::LayerProperties>& layers, const char* name) {
	return std::any_of(layers.begin(), layers.end(),
	                   [name](const auto& layer) { return strcmp(layer.layerName, name) == 0; });
}

static void GetSurfaceCapabilities(vk::PhysicalDevice physical_device, vk::SurfaceKHR surface,
                                   SurfaceCapabilities& r) {
	RequireVulkanSuccess(physical_device.getSurfaceCapabilitiesKHR(surface, &r.capabilities),
	                     "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");

	r.formats = EnumerateVulkan<vk::SurfaceFormatKHR>( // @suppress("Ambiguous problem")
	    "vkGetPhysicalDeviceSurfaceFormatsKHR", [&](uint32_t* count, vk::SurfaceFormatKHR* values) {
		    return physical_device.getSurfaceFormatsKHR(surface, count, values);
	    });
	EXIT_NOT_IMPLEMENTED(r.formats.empty());

	r.present_modes = EnumerateVulkan<vk::PresentModeKHR>( // @suppress("Ambiguous problem")
	    "vkGetPhysicalDeviceSurfacePresentModesKHR",
	    [&](uint32_t* count, vk::PresentModeKHR* values) {
		    return physical_device.getSurfacePresentModesKHR(surface, count, values);
	    });
	EXIT_NOT_IMPLEMENTED(r.present_modes.empty());
}

static bool CheckFormat(vk::PhysicalDevice device, vk::Format format,
                        vk::FormatFeatureFlags features) {
	return (device.getFormatProperties(format).optimalTilingFeatures & features) == features;
}

static uint32_t VulkanFindQueueFamily(vk::PhysicalDevice device, vk::SurfaceKHR surface) {
	EXIT_IF(device == nullptr);
	EXIT_IF(surface == nullptr);

	uint32_t queue_family_count = 0;
	device.getQueueFamilyProperties(&queue_family_count, nullptr);
	std::vector<vk::QueueFamilyProperties> queue_families(queue_family_count);
	device.getQueueFamilyProperties(&queue_family_count, queue_families.data());

	const auto required = vk::QueueFlagBits::eGraphics | vk::QueueFlagBits::eCompute;
	for (uint32_t family = 0; family < queue_family_count; family++) {
		const auto& properties             = queue_families[family];
		vk::Bool32  presentation_supported = VK_FALSE;
		RequireVulkanSuccess(device.getSurfaceSupportKHR(family, surface, &presentation_supported),
		                     "vkGetPhysicalDeviceSurfaceSupportKHR");

		LOGF("\tqueue family: %s [count = %u], [present = %s]\n",
		     vk::to_string(properties.queueFlags).c_str(), properties.queueCount,
		     (presentation_supported == VK_TRUE ? "true" : "false"));
		if (properties.queueCount != 0 && (properties.queueFlags & required) == required &&
		    presentation_supported == VK_TRUE) {
			LOGF("\tselected universal queue family %u\n", family);
			return family;
		}
	}
	return static_cast<uint32_t>(-1);
}

// On failure out_device is null and out_rejections says why each device was skipped.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
static void VulkanFindPhysicalDevice(vk::Instance instance, vk::SurfaceKHR surface,
                                     const std::vector<const char*>& device_extensions,
                                     vk::PhysicalDevice& out_device, uint32_t& out_queue_family,
                                     std::string& out_rejections) {
	EXIT_IF(instance == nullptr);
	EXIT_IF(surface == nullptr);

	auto devices = EnumerateVulkan<vk::PhysicalDevice>(
	    "vkEnumeratePhysicalDevices", [&](uint32_t* count, vk::PhysicalDevice* values) {
		    return instance.enumeratePhysicalDevices(count, values);
	    });
	EXIT_NOT_IMPLEMENTED(devices.empty());

	if (Config::GetGpuIndex() >= 0) {
		if (static_cast<size_t>(Config::GetGpuIndex()) < devices.size()) {
			devices = {devices[Config::GetGpuIndex()]};
		} else {
			LOGF("Vulkan GPU index %d is unavailable; selecting automatically\n",
			     Config::GetGpuIndex());
		}
	} else if (vk::PhysicalDevice headset; Vr::OpenXrPhysicalDevice(instance, headset)) {
		devices = {headset}; // The headset runtime renders on this GPU.
	}

	vk::PhysicalDevice best_device       = nullptr;
	uint32_t           best_queue_family = static_cast<uint32_t>(-1);

	for (const auto& device: devices) {
		bool skip_device = false;

		vk::PhysicalDeviceProperties device_properties {};
		device.getProperties(&device_properties);

		const auto reject = [&](const std::string& reason) {
			LOGF("%s\n", reason.c_str());
			out_rejections +=
			    skip_device ? "; " : fmt::format("\n  {}: ", device_properties.deviceName.data());
			out_rejections += reason;
			skip_device = true;
		};

		LOGF("Vulkan device: %s\n", device_properties.deviceName.data());
		if (device_properties.apiVersion < VULKAN_TARGET_API_VERSION) {
			reject(fmt::format("Vulkan {}.{} is required, but device supports only {}.{}.{}",
			                   VK_VERSION_MAJOR(VULKAN_TARGET_API_VERSION),
			                   VK_VERSION_MINOR(VULKAN_TARGET_API_VERSION),
			                   VK_VERSION_MAJOR(device_properties.apiVersion),
			                   VK_VERSION_MINOR(device_properties.apiVersion),
			                   VK_VERSION_PATCH(device_properties.apiVersion)));
			continue;
		}

		vk::PhysicalDeviceRobustness2FeaturesEXT robustness2 {};
		vk::PhysicalDeviceVulkan11Features       features11 {.pNext = &robustness2};
		vk::PhysicalDeviceVulkan12Features       features12 {.pNext = &features11};
		vk::PhysicalDeviceVulkan13Features       features13 {.pNext = &features12};
		vk::PhysicalDeviceFeatures2              device_features2 {.pNext = &features13};
		device.getFeatures2(&device_features2);

		const auto queue_family = VulkanFindQueueFamily(device, surface);
		if (queue_family == static_cast<uint32_t>(-1)) {
			reject("No universal graphics, compute, and presentation queue");
		}

		const auto check_feature = [&](vk::Bool32 supported, const char* name) {
			if (supported != VK_TRUE) {
				reject(fmt::format("{} is not supported", name));
			}
		};

		// What the shaders and descriptors of the presenter, the upscalers and frame generation may use. The game's own drawing
		// is not Vulkan's.
		check_feature(features12.samplerMirrorClampToEdge, "samplerMirrorClampToEdge");
		check_feature(features11.storageBuffer16BitAccess, "storageBuffer16BitAccess");
		check_feature(features12.storageBuffer8BitAccess, "storageBuffer8BitAccess");
		check_feature(features12.timelineSemaphore, "timelineSemaphore");
		check_feature(features12.bufferDeviceAddress, "bufferDeviceAddress");
		check_feature(features12.shaderBufferInt64Atomics, "shaderBufferInt64Atomics");
		check_feature(features12.shaderSampledImageArrayNonUniformIndexing,
		              "shaderSampledImageArrayNonUniformIndexing");
		check_feature(features12.shaderStorageImageArrayNonUniformIndexing,
		              "shaderStorageImageArrayNonUniformIndexing");
		check_feature(features12.shaderStorageBufferArrayNonUniformIndexing,
		              "shaderStorageBufferArrayNonUniformIndexing");
		check_feature(features12.descriptorBindingSampledImageUpdateAfterBind,
		              "descriptorBindingSampledImageUpdateAfterBind");
		check_feature(features12.descriptorBindingUpdateUnusedWhilePending,
		              "descriptorBindingUpdateUnusedWhilePending");
		check_feature(features12.descriptorBindingPartiallyBound,
		              "descriptorBindingPartiallyBound");
		check_feature(features13.robustImageAccess, "robustImageAccess");
		check_feature(robustness2.nullDescriptor, "nullDescriptor");
		check_feature(features13.dynamicRendering, "dynamicRendering");
		check_feature(features13.synchronization2, "synchronization2");
		check_feature(device_features2.features.fragmentStoresAndAtomics,
		              "fragmentStoresAndAtomics");

		check_feature(device_features2.features.samplerAnisotropy, "samplerAnisotropy");
		check_feature(device_features2.features.robustBufferAccess, "robustBufferAccess");
		check_feature(device_features2.features.shaderStorageImageWriteWithoutFormat,
		              "shaderStorageImageWriteWithoutFormat");

		check_feature(device_features2.features.shaderImageGatherExtended,
		              "shaderImageGatherExtended");
		if (!skip_device) {
			auto available_extensions = EnumerateVulkan<vk::ExtensionProperties>(
			    "vkEnumerateDeviceExtensionProperties",
			    [&](uint32_t* count, vk::ExtensionProperties* values) {
				    return device.enumerateDeviceExtensionProperties(nullptr, count, values);
			    });
			EXIT_NOT_IMPLEMENTED(available_extensions.empty());

			for (const char* ext: device_extensions) {
				if (!HasExtension(available_extensions, ext)) {
					reject(fmt::format("{} is not supported", ext));
				}
			}

			if (skip_device) {
				for (const auto& ext: available_extensions) {
					LOGF("Vulkan available extension: %s, version = %u\n", ext.extensionName.data(),
					     ext.specVersion);
				}
			}
		}

		SurfaceCapabilities candidate_capabilities;
		if (!skip_device) {
			GetSurfaceCapabilities(device, surface, candidate_capabilities);

			if (!(candidate_capabilities.capabilities.supportedUsageFlags &
			      vk::ImageUsageFlagBits::eTransferDst)) {
				reject("Surface cannot be destination of blit");
			}
		}

		const auto check_format = [&](vk::Format format, vk::FormatFeatureFlags features,
		                              const char* usage) {
			if (!skip_device && !CheckFormat(device, format, features)) {
				reject(fmt::format("Format vk::Format::e{} cannot be used as {}",
				                   vk::to_string(format), usage));
			}
		};

		const auto texture_features =
		    vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eTransferDst;
		const auto storage_features =
		    vk::FormatFeatureFlagBits::eStorageImage | vk::FormatFeatureFlagBits::eTransferDst;

		check_format(vk::Format::eR8G8B8A8Srgb, texture_features, "texture");
		check_format(vk::Format::eR8Unorm, texture_features, "texture");
		check_format(vk::Format::eR8G8Unorm, texture_features, "texture");

		for (const auto [srgb, unorm]:
		     {std::pair {vk::Format::eR8G8B8A8Srgb, vk::Format::eR8G8B8A8Unorm},
		      std::pair {vk::Format::eB8G8R8A8Srgb, vk::Format::eB8G8R8A8Unorm}}) {
			if (!skip_device && !CheckFormat(device, srgb, storage_features)) {
				LOGF("Format vk::Format::e%s cannot be used as storage image\n",
				     vk::to_string(srgb).c_str());
				check_format(unorm, storage_features, "storage image");
			}
		}

		if (!skip_device && device_properties.limits.maxSamplerAnisotropy < 16.0f) {
			reject("maxSamplerAnisotropy < 16.0f");
		}

		if (skip_device) {
			continue;
		}

		// The PS5's APU, whatever other GPU is there: the presenter imports the display buffers the native path has on it.
		if (best_device == nullptr || NativeGpu::IsPs5Apu(device_properties.vendorID, device_properties.deviceID)) {
			best_device       = device;
			best_queue_family = queue_family;
		}
	}

	out_device       = best_device;
	out_queue_family = best_queue_family;
}

static vk::Device VulkanCreateDevice(GraphicContext&          graphics,
                                     std::vector<const char*> device_extensions) {
	const auto physical_device = graphics.physical_device;
	const auto queue_family    = graphics.queue_family;
	EXIT_IF(physical_device == nullptr);
	EXIT_IF(queue_family == static_cast<uint32_t>(-1));

	const auto available_extensions = EnumerateVulkan<vk::ExtensionProperties>(
	    "vkEnumerateDeviceExtensionProperties",
	    [&](uint32_t* count, vk::ExtensionProperties* values) {
		    return physical_device.enumerateDeviceExtensionProperties(nullptr, count, values);
	    });
	// Enables an optional extension the device has.
	const auto add = [&](const char* name) {
		const bool available = HasExtension(available_extensions, name);
		if (available) device_extensions.push_back(name);
		return available;
	};
	// Optional feature structs stay in the query only with their extension.
	vk::StructureChain<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan12Features,
	                   vk::PhysicalDeviceVulkan13Features, vk::PhysicalDeviceRobustness2FeaturesEXT,
	                   vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR,
	                   vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>
	    supported;
	auto& [supported2, supported12, supported13, robustness2, workgroup_layout, compute_derivatives] = supported;
	graphics.memory_budget_ext_enabled = add(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
#if defined(__linux__)
	const char* direct         = std::getenv("KYTY_DIRECT_PRESENT");
	const bool  direct_present = direct != nullptr && direct[0] == '1';
	// Importing the BC-250 native path's buffers (dma-bufs) for zero-copy presentation.
	if (HasExtension(available_extensions, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
	    HasExtension(available_extensions, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) {
		add(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
		add(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
		graphics.dma_buf_import_enabled = true;
		// KYTY_PRESENT_TILED_IMPORT=1: display buffers imported as tiled images (swapchain.cpp, PresentTiledImport).
		// KYTY_PRESENT_DCC_COMPARE=N (test, swapchain.cpp) imports display buffers with modifiers too.
		// KYTY_PRESENT_DCC_IMPORT=1/2 (swapchain.cpp) too.
		const char* dcc_compare = std::getenv("KYTY_PRESENT_DCC_COMPARE");
		const char* dcc_import  = Libs::Graphics::NativeGpu::PresentDccImportSetting();
		// KYTY_DIRECT_PRESENT=1: the pictures that Kyty makes for the display (scanOutImage.h) are made with one.
		if (const char* v = Libs::Graphics::NativeGpu::PresentTiledImportSetting();
		    (v != nullptr && v[0] == '1' && v[1] == '\0') || (dcc_compare != nullptr && dcc_compare[0] >= '1' && dcc_compare[0] <= '9') ||
		    (dcc_import != nullptr && dcc_import[0] >= '1' && dcc_import[0] <= '3' && dcc_import[1] == '\0') ||
		    direct_present) {
			graphics.drm_modifier_import_enabled = add(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
		}
	}
	// KYTY_FRAMEGEN=mako (picture/framegen/mako/timeline.h): the timeline semaphore shared with mako-fg-host. Not asked for otherwise.
	// KYTY_FLIP_AHEAD_FENCE (nativeShadow.h): the title's job fence, imported as a semaphore for a flip queued ahead.
	// KYTY_DIRECT_PRESENT=1: the display waits for the presenter's own pictures by itself (frameDisplay.h).
	if ((Picture::Control::Mako::Selected() && graphics.dma_buf_import_enabled) || Libs::Graphics::NativeGpu::FlipAheadFenceOn() || direct_present) {
		graphics.external_semaphore_fd_enabled = add(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
	}
#endif
	const bool extended_dynamic_state = add(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
	if (!add(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME)) {
		supported.unlink<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
	}
	if (!add(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)) {
		supported.unlink<vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>();
	}
	Vr::OpenXrAppendExtensions(device_extensions, available_extensions, true);
	if (Libs::SystemService::HdrCalibration::Store::MetadataWanted()) {
		(void)add(VK_EXT_HDR_METADATA_EXTENSION_NAME); // (swapchain.cpp sets it on an HDR10 swapchain)
	}
	physical_device.getFeatures2(&supported2);

	auto features12                     = WindowContext::RequiredVulkan12Features();
	features12.shaderSharedInt64Atomics = supported12.shaderSharedInt64Atomics;

	vk::StructureChain<
	    vk::PhysicalDeviceProperties2, vk::PhysicalDeviceFloatControlsProperties,
	    vk::PhysicalDeviceRobustness2PropertiesEXT, vk::PhysicalDeviceVulkan11Properties,
	    vk::PhysicalDeviceSubgroupSizeControlProperties>
	    properties;
	auto& [properties2, float_controls, robustness2_props, properties11, subgroup_control] = properties;
	physical_device.getProperties2(&properties2);
	EXIT_NOT_IMPLEMENTED(!(properties11.subgroupSupportedOperations & vk::SubgroupFeatureFlagBits::eVote));
	graphics.physical_device_properties = properties2.properties;
	LOGF("Select device: %s\n", graphics.physical_device_properties.deviceName.data());

	const auto subgroup_stages = subgroup_control.requiredSubgroupSizeStages;
	const bool subgroup_size_control =
	    supported13.subgroupSizeControl == VK_TRUE &&
	    (subgroup_stages & vk::ShaderStageFlagBits::eCompute) &&
	    subgroup_control.minSubgroupSize <= 64 && subgroup_control.maxSubgroupSize >= 64;
	LOGF("Vulkan subgroup: default=%u min=%u max=%u stages=0x%08x size_control=%s\n", properties11.subgroupSize,
	     subgroup_control.minSubgroupSize, subgroup_control.maxSubgroupSize,
	     static_cast<vk::ShaderStageFlags::MaskType>(subgroup_stages), subgroup_size_control ? "true" : "false");
	// A coarser alignment rounds the range up past the guest's last byte.
	const bool robust_buffer_access =
	    robustness2.robustBufferAccess2 &&
	    robustness2_props.robustStorageBufferAccessSizeAlignment == 1u;
	// Device selection checks the other required features.
	EXIT_NOT_IMPLEMENTED(supported2.features.shaderInt64 != VK_TRUE);
	vk::PhysicalDeviceFeatures device_features {};
	device_features.fragmentStoresAndAtomics = VK_TRUE;
	device_features.samplerAnisotropy        = VK_TRUE;
	device_features.robustBufferAccess       = VK_TRUE;
	device_features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
	device_features.shaderStorageImageMultisample =
	    supported2.features.shaderStorageImageMultisample;
	device_features.shaderImageGatherExtended            = VK_TRUE;
	// Storage image sample counts beyond 1x require the feature.
	if (!device_features.shaderStorageImageMultisample) {
		graphics.physical_device_properties.limits.storageImageSampleCounts =
		    vk::SampleCountFlagBits::e1;
	}
	device_features.shaderInt64 = VK_TRUE;
	device_features.shaderFloat64 =
	    supported2.features.shaderFloat64 && float_controls.shaderSignedZeroInfNanPreserveFloat64;

	auto features13                = WindowContext::RequiredVulkan13Features();
	features13.robustImageAccess   = supported13.robustImageAccess;
	features13.subgroupSizeControl = subgroup_size_control;

	LOGF("Vulkan robustness: robustImageAccess=%s robustImageAccess2=%s buffer bounds=%s\n",
	     features13.robustImageAccess == VK_TRUE ? "true" : "false",
	     robustness2.robustImageAccess2 == VK_TRUE ? "true" : "false",
	     robust_buffer_access ? "robustBufferAccess2" : "shader checks");

	const float                     queue_priority = 1.0f;
	const vk::DeviceQueueCreateInfo queue_create_info {
	    .queueFamilyIndex = queue_family, .queueCount = 1, .pQueuePriorities = &queue_priority};
	const auto                 extension_count = static_cast<uint32_t>(device_extensions.size());
	const vk::DeviceCreateInfo create_info {.queueCreateInfoCount    = 1,
	                                        .pQueueCreateInfos       = &queue_create_info,
	                                        .enabledExtensionCount   = extension_count,
	                                        .ppEnabledExtensionNames = device_extensions.data(),
	                                        .pEnabledFeatures        = &device_features};
	// Robustness2 enables what the device has; selection requires nullDescriptor.
	vk::StructureChain create {
	    create_info, WindowContext::RequiredVulkan11Features(), features12, features13, robustness2,
	    vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR {
	        .workgroupMemoryExplicitLayout = workgroup_layout.workgroupMemoryExplicitLayout},
	    compute_derivatives,
	    // RADV (Mesa 26.3) creates its PS epilog cache only when this EXT feature is enabled.
	    vk::PhysicalDeviceExtendedDynamicStateFeaturesEXT {.extendedDynamicState = VK_TRUE}};
	if (!workgroup_layout.workgroupMemoryExplicitLayout) {
		create.unlink<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
	}
	if (!compute_derivatives.computeDerivativeGroupQuads) {
		create.unlink<vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>();
	}
	if (!extended_dynamic_state) {
		create.unlink<vk::PhysicalDeviceExtendedDynamicStateFeaturesEXT>();
	}
	vk::Device device = nullptr;
	RequireVulkanSuccess(physical_device.createDevice(&create.get(), nullptr, &device),
	                     "vkCreateDevice");
#if defined(__linux__)
	// KYTY_PRESENT_DCC_IMPORT / KYTY_PRESENT_DCC_COMPARE: the registration carve (videoOut.cpp) and the whole-block plain
	// copies only pay off when this driver offers the DCC import modifier (RADV with patch 0008 and
	// RADV_BC250_KYTY_DCC_IMPORT=1). Checked once here, before any title registers a display buffer; the presenter still
	// checks the exact format per buffer (swapchain.cpp, DccCompare::Listed).
	{
		constexpr uint64_t kDccImportModifier = 0x020000000091bb02ull;
		// A layout the texture unit does not read (256B blocks, not independent: Silksong): offered by the driver that
		// offers every layout, with the CB's decompress.
		constexpr uint64_t kDccDecompressModifier = 0x020000000088bb02ull;
		bool               offered                = false;
		bool               decompress             = false;
		if (graphics.drm_modifier_import_enabled) {
			const auto need = vk::FormatFeatureFlagBits::eDisjoint | vk::FormatFeatureFlagBits::eTransferSrc;
			for (const auto format: {vk::Format::eA2B10G10R10UnormPack32, vk::Format::eA2R10G10B10UnormPack32,
			                         vk::Format::eB8G8R8A8Unorm, vk::Format::eR8G8B8A8Unorm}) {
				vk::DrmFormatModifierPropertiesListEXT list {};
				vk::FormatProperties2                  props {};
				props.pNext = &list;
				physical_device.getFormatProperties2(format, &props);
				std::vector<vk::DrmFormatModifierPropertiesEXT> mods(list.drmFormatModifierCount);
				list.pDrmFormatModifierProperties = mods.data();
				physical_device.getFormatProperties2(format, &props);
				for (const auto& m: mods) {
					offered = offered || (m.drmFormatModifier == kDccImportModifier && m.drmFormatModifierPlaneCount == 2 &&
					                      (m.drmFormatModifierTilingFeatures & need) == need);
					decompress = decompress || (m.drmFormatModifier == kDccDecompressModifier && m.drmFormatModifierPlaneCount == 2 &&
					                            (m.drmFormatModifierTilingFeatures & need) == need);
				}
			}
			std::fprintf(stderr, "presenter: DCC import modifier %s by the driver%s\n", offered ? "offered" : "not offered",
			             offered && decompress ? ", every layout (decompress)" : "");
		}
		Libs::Graphics::NativeGpu::SetDccImportDriverOffered(offered);
		Libs::Graphics::NativeGpu::SetDccDecompressDriverOffered(offered && decompress);
	}
#endif
	return device;
}

static void VulkanGetExtensions(VulkanExtensions& r) {
	uint32_t required_extensions_count = 0;

	const char* const* extensions = SDL_Vulkan_GetInstanceExtensions(&required_extensions_count);
	EXIT_NOT_IMPLEMENTED(extensions == nullptr);
	EXIT_NOT_IMPLEMENTED(required_extensions_count == 0);
	r.required_extensions.assign(extensions, extensions + required_extensions_count);

	r.available_extensions =
	    EnumerateVulkan<vk::ExtensionProperties>( // @suppress("Ambiguous problem")
	        "vkEnumerateInstanceExtensionProperties",
	        [](uint32_t* count, vk::ExtensionProperties* values) {
		        return vk::enumerateInstanceExtensionProperties(nullptr, count, values);
	        });

	r.enable_validation_layers = Config::VulkanValidationEnabled();
	if (Config::HdrEnabled() &&
	    HasExtension(r.available_extensions, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) &&
	    !HasExtension(r.required_extensions, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) {
		r.required_extensions.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
	}

	if (HasExtension(r.available_extensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
		r.required_extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
	} else {
		r.enable_validation_layers = false;
	}

	for (const char* ext: r.required_extensions) {
		LOGF("Vulkan required extension: %s\n", ext);
	}

	for (const auto& ext: r.available_extensions) {
		LOGF("Vulkan available extension: %s, version = %u\n", ext.extensionName.data(),
		     ext.specVersion);
	}

	r.available_layers = EnumerateVulkan<vk::LayerProperties>( // @suppress("Ambiguous problem")
	    "vkEnumerateInstanceLayerProperties", [](uint32_t* count, vk::LayerProperties* values) {
		    return vk::enumerateInstanceLayerProperties(count, values);
	    });

	for (const auto& l: r.available_layers) {
		LOGF("Vulkan available layer: %s, specVersion = %u, implVersion = %u, %s\n",
		     l.layerName.data(), l.specVersion, l.implementationVersion, l.description.data());
	}

	if (r.enable_validation_layers && !HasLayer(r.available_layers, kValidationLayer)) {
		LOGF("no validation layer: %s\n", kValidationLayer);
		r.enable_validation_layers = false;
	}

	if (r.enable_validation_layers) {
		auto available_extensions = EnumerateVulkan<vk::ExtensionProperties>(
		    "vkEnumerateInstanceExtensionProperties",
		    [](uint32_t* count, vk::ExtensionProperties* values) {
			    return vk::enumerateInstanceExtensionProperties(kValidationLayer, count, values);
		    });

		for (const auto& ext: available_extensions) {
			LOGF("VK_LAYER_KHRONOS_validation available extension: %s, version = %u\n",
			     ext.extensionName.data(), ext.specVersion);
		}

		if (HasExtension(available_extensions, VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME)) {
			r.required_extensions.push_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
		} else {
			r.enable_validation_layers = false;
		}
	}
}

static VKAPI_ATTR vk::Bool32 VKAPI_CALL VulkanDebugMessengerCallback(
    vk::DebugUtilsMessageSeverityFlagBitsEXT      message_severity,
    vk::DebugUtilsMessageTypeFlagsEXT             message_types,
    const vk::DebugUtilsMessengerCallbackDataEXT* callback_data, void* /*user_data*/) {
	EXIT_IF(callback_data == nullptr);
	EXIT_IF(callback_data->pMessage == nullptr);

	const char*     severity_str   = nullptr;
	fmt::text_style severity_style = Log::Color::Default;
	bool            skip           = false;
	bool            error          = false;
	switch (message_severity) {
		case vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose:
			severity_str   = "V";
			severity_style = Log::Color::BrightWhite;
			skip           = true;
			break;
		case vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo:
			severity_str   = "I";
			severity_style = Log::Color::Default;
			skip           = true;
			break;
		case vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning:
			severity_str   = "W";
			severity_style = Log::Color::Red;
			break;
		case vk::DebugUtilsMessageSeverityFlagBitsEXT::eError:
			severity_str   = "E";
			severity_style = Log::Color::BrightRed;
			// Only validation errors are fatal; GENERAL-type errors can come
			// from unrelated loader/layer issues (e.g. a broken overlay).
			error = static_cast<bool>(message_types &
			                          vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation);
			break;
		default: severity_str = "?";
	}

	if (error) {
		EXIT("[Vulkan][%s][%u]: %s\n", severity_str, static_cast<uint32_t>(message_types),
		     callback_data->pMessage);
	}

	if (!skip) {
		LOGF_COLOR(severity_style, "[Vulkan][%s][%u]: %s\n", severity_str,
		           static_cast<uint32_t>(message_types), callback_data->pMessage);
	}

	return VK_FALSE;
}

static void VulkanCheckInstanceVersion() {
	uint32_t version = VK_API_VERSION_1_0;

	if (VULKAN_HPP_DEFAULT_DISPATCHER.vkEnumerateInstanceVersion != nullptr) {
		auto result = vk::enumerateInstanceVersion(&version);
		if (result != vk::Result::eSuccess) {
			EXIT("Could not query Vulkan loader version: %s\n", vk::to_string(result).c_str());
		}
	}

	LOGF("Vulkan loader version: %u.%u.%u\n", VK_VERSION_MAJOR(version), VK_VERSION_MINOR(version),
	     VK_VERSION_PATCH(version));
	if (version < VULKAN_TARGET_API_VERSION) {
		EXIT("Vulkan %u.%u is required, but loader supports only %u.%u.%u\n",
		     VK_VERSION_MAJOR(VULKAN_TARGET_API_VERSION),
		     VK_VERSION_MINOR(VULKAN_TARGET_API_VERSION), VK_VERSION_MAJOR(version),
		     VK_VERSION_MINOR(version), VK_VERSION_PATCH(version));
	}
}

void WindowContext::CreateVulkan() {
	EXIT_IF(window == nullptr);
	EXIT_IF(graphic_ctx.instance != nullptr);
	EXIT_IF(graphic_ctx.physical_device != nullptr);
	EXIT_IF(graphic_ctx.device != nullptr);
	EXIT_IF(surface != nullptr);

	auto get_instance_proc_addr =
	    reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
	if (get_instance_proc_addr == nullptr) {
		EXIT("Could not load Vulkan: %s\n", SDL_GetError());
	}
	VULKAN_HPP_DEFAULT_DISPATCHER.init(get_instance_proc_addr);

	Vr::OpenXrInit();

	VulkanExtensions r;
	VulkanGetExtensions(r);
	Vr::OpenXrAppendExtensions(r.required_extensions, r.available_extensions, false);
	VulkanCheckInstanceVersion();

	const vk::ApplicationInfo app_info {.pApplicationName   = "Kyty",
	                                    .applicationVersion = 1,
	                                    .pEngineName        = "Kyty",
	                                    .engineVersion      = 1,
	                                    .apiVersion         = VULKAN_TARGET_API_VERSION};

	vk::DebugUtilsMessengerCreateInfoEXT dbg_create_info {};
	dbg_create_info.messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose |
	                                  vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo |
	                                  vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning |
	                                  vk::DebugUtilsMessageSeverityFlagBitsEXT::eError;
	dbg_create_info.messageType     = vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral |
	                                  vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation |
	                                  vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance;
	dbg_create_info.pfnUserCallback = VulkanDebugMessengerCallback;

	vk::InstanceCreateInfo inst_info {};
	inst_info.pNext                   = (r.enable_validation_layers ? &dbg_create_info : nullptr);
#if defined(__APPLE__)
	// MoltenVK requires VK_KHR_portability_enumeration + flag to surface
	// portability devices. Without this, enumeratePhysicalDevices hides the
	// MoltenVK adapter on some driver versions.
	if (HasExtension(r.available_extensions, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
		if (!HasExtension(r.required_extensions, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
			r.required_extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
		}
		inst_info.flags |= vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR;
		LOGF("Vulkan instance: enabled %s\n", VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
	}
#endif
	inst_info.pApplicationInfo        = &app_info;
	inst_info.enabledExtensionCount   = static_cast<uint32_t>(r.required_extensions.size());
	inst_info.ppEnabledExtensionNames = r.required_extensions.data();
	inst_info.enabledLayerCount       = r.enable_validation_layers ? 1u : 0u;
	inst_info.ppEnabledLayerNames     = &kValidationLayer;

	const vk::Result result = vk::createInstance(&inst_info, nullptr, &graphic_ctx.instance);
	switch (result) {
		case vk::Result::eSuccess: break;
		case vk::Result::eErrorIncompatibleDriver:
			EXIT("Unable to find a compatible Vulkan Driver");
		default: EXIT("Could not create a Vulkan instance (for unknown reasons)");
	}
	VULKAN_HPP_DEFAULT_DISPATCHER.init(graphic_ctx.instance);

	if (r.enable_validation_layers) {
		dbg_create_info.pNext = nullptr;
		if (graphic_ctx.instance.createDebugUtilsMessengerEXT(
		        &dbg_create_info, nullptr, &graphic_ctx.debug_messenger) != vk::Result::eSuccess) {
			EXIT("Could not create debug messenger");
		}
	}

	RecreateSurface();

	std::vector<const char*> device_extensions = {
	    VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
	    VK_EXT_ROBUSTNESS_2_EXTENSION_NAME, "VK_KHR_maintenance1"};

	std::string rejected_devices;
	VulkanFindPhysicalDevice(graphic_ctx.instance, surface, device_extensions,
	                         graphic_ctx.physical_device, graphic_ctx.queue_family,
	                         rejected_devices);

	if (graphic_ctx.physical_device == nullptr) {
		EXIT("Could not find suitable device:%s", rejected_devices.c_str());
	}

	graphic_ctx.physical_device.getMemoryProperties(&graphic_ctx.physical_device_memory_properties);
	graphic_ctx.device = VulkanCreateDevice(graphic_ctx, std::move(device_extensions));
	VULKAN_HPP_DEFAULT_DISPATCHER.init(graphic_ctx.device);
	graphic_ctx.device.getQueue(graphic_ctx.queue_family, 0, &graphic_ctx.queue);
	EXIT_IF(graphic_ctx.queue == nullptr);

	if (!graphic_ctx.CreateAllocator()) {
		EXIT("Could not create Vulkan memory allocator");
	}

	render_context = std::make_unique<RenderContext>(graphic_ctx);
	LibKernel::Memory::InstallGpuResources(render_context.get());
	presenter = std::make_unique<Presenter>(*this);
	Vr::OpenXrStartSession(graphic_ctx);
}

void WindowContext::RefreshSurfaceCapabilities() {
	EXIT_IF(graphic_ctx.physical_device == nullptr || surface == nullptr);
	GetSurfaceCapabilities(graphic_ctx.physical_device, surface, surface_capabilities);
}

void WindowContext::RecreateSurface() {
	EXIT_IF(window == nullptr || graphic_ctx.instance == nullptr);
	if (surface != nullptr) {
		graphic_ctx.instance.destroySurfaceKHR(surface, nullptr);
		surface = nullptr;
	}
	vk::SurfaceKHR::CType native_surface = VK_NULL_HANDLE;
	if (!SDL_Vulkan_CreateSurface(window, static_cast<vk::Instance::CType>(graphic_ctx.instance),
	                              nullptr, &native_surface)) {
		EXIT("Could not create the Vulkan surface: %s\n", SDL_GetError());
	}
	surface = native_surface;
}

WindowContext::~WindowContext() {
	Vr::OpenXrShutdown();
	ShutdownSystemOverlayInput();
	presenter.reset();
	LibKernel::Memory::InstallGpuResources(nullptr);
	render_context.reset();

	if (graphic_ctx.device != nullptr) {
		RequireVulkanSuccess(graphic_ctx.device.waitIdle(), "wait for Vulkan device shutdown");
		graphic_ctx.DestroyAllocator();
		graphic_ctx.device.destroy(nullptr);
		graphic_ctx.device = nullptr;
		graphic_ctx.queue  = nullptr;
	}
	if (surface != nullptr) {
		graphic_ctx.instance.destroySurfaceKHR(surface, nullptr);
		surface = nullptr;
	}
	if (graphic_ctx.debug_messenger != nullptr) {
		graphic_ctx.instance.destroyDebugUtilsMessengerEXT(graphic_ctx.debug_messenger, nullptr);
		graphic_ctx.debug_messenger = nullptr;
	}
	if (graphic_ctx.instance != nullptr) {
		graphic_ctx.instance.destroy(nullptr);
		graphic_ctx.instance        = nullptr;
		graphic_ctx.physical_device = nullptr;
	}
	if (window != nullptr) {
		SDL_DestroyWindow(window);
		window = nullptr;
	}
	SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
}

} // namespace Libs::Graphics
