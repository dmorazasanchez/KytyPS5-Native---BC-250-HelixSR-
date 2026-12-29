#include "graphics/presentation/window/scanOutImage.h"

#include "graphics/host_gpu/graphicContext.h"
#include "graphics/presentation/window/directPresent.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <utility>

namespace Libs::Graphics {

namespace {

constexpr auto kDmaBuf = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;

vk::ImageCreateInfo InfoOf(vk::Extent2D extent, vk::Format format, vk::ImageUsageFlags usage, const void* next) {
	vk::ImageCreateInfo info {};
	info.pNext         = next;
	info.imageType     = vk::ImageType::e2D;
	info.format        = format;
	info.extent        = vk::Extent3D {extent.width, extent.height, 1};
	info.mipLevels     = 1;
	info.arrayLayers   = 1;
	info.samples       = vk::SampleCountFlagBits::e1;
	info.tiling        = vk::ImageTiling::eDrmFormatModifierEXT;
	info.usage         = usage;
	info.sharingMode   = vk::SharingMode::eExclusive;
	info.initialLayout = vk::ImageLayout::eUndefined;
	return info;
}

} // namespace

bool CanMakeScanOutImages(const GraphicContext& graphics) {
	return graphics.drm_modifier_import_enabled && graphics.dma_buf_import_enabled;
}

uint64_t ScanOutVramSize(const GraphicContext& graphics) {
#if defined(__linux__)
	const uint32_t want_vendor = graphics.physical_device_properties.vendorID;
	const uint32_t want_device = graphics.physical_device_properties.deviceID;
	auto read_u64 = [](const std::filesystem::path& path, int base, uint64_t* out) -> bool {
		std::ifstream in(path);
		std::string   text;
		if (!(in >> text)) {
			return false;
		}
		char*              end   = nullptr;
		const unsigned long long value = std::strtoull(text.c_str(), &end, base);
		if (end == text.c_str()) {
			return false;
		}
		*out = static_cast<uint64_t>(value);
		return true;
	};
	std::error_code ec;
	uint64_t        fallback = 0;
	for (const auto& entry: std::filesystem::directory_iterator("/sys/class/drm", ec)) {
		const std::string name = entry.path().filename().string();
		if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) {
			continue;
		}
		const auto dev   = entry.path() / "device";
		uint64_t   total = 0;
		if (!read_u64(dev / "mem_info_vram_total", 10, &total) || total == 0) {
			continue;
		}
		uint64_t vendor = 0, device = 0;
		if (want_vendor != 0 && read_u64(dev / "vendor", 16, &vendor) && read_u64(dev / "device", 16, &device) &&
		    vendor == want_vendor && device == want_device) {
			return total;
		}
		if (fallback == 0) {
			fallback = total;
		}
	}
	if (fallback != 0) {
		return fallback;
	}
#endif
	const auto& heaps = graphics.physical_device_memory_properties;
	uint64_t    vram  = 0;
	for (uint32_t i = 0; i < heaps.memoryHeapCount; i++) {
		if (heaps.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
			vram = std::max<uint64_t>(vram, heaps.memoryHeaps[i].size);
		}
	}
	return vram;
}

void FreeScanOutImage(GraphicContext& graphics, ScanOutImage* image) {
	graphics.device.destroyImage(image->image, nullptr);
	graphics.device.freeMemory(image->memory, nullptr);
	*image = {};
}

bool MakeScanOutImage(GraphicContext& graphics, vk::Extent2D extent, vk::Format format, vk::ImageUsageFlags usage, ScanOutImage* out) {
	const auto                                  device = graphics.device;
	vk::ImageDrmFormatModifierListCreateInfoEXT modifiers {};
	modifiers.drmFormatModifierCount = 1;
	modifiers.pDrmFormatModifiers    = &kScanOutModifier;
	vk::ExternalMemoryImageCreateInfo external {};
	external.handleTypes = kDmaBuf;
	external.pNext       = &modifiers;
	const auto   info    = InfoOf(extent, format, usage, &external);
	ScanOutImage made;
	if (device.createImage(&info, nullptr, &made.image) != vk::Result::eSuccess) {
		return false;
	}
	const auto  requirements = device.getImageMemoryRequirements(made.image);
	const auto& types        = graphics.physical_device_memory_properties;
	uint32_t    type         = 0;
	while (type < types.memoryTypeCount && ((requirements.memoryTypeBits >> type & 1u) == 0 ||
	                                        !(types.memoryTypes[type].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal))) {
		type++;
	}
	vk::MemoryDedicatedAllocateInfo dedicated {};
	dedicated.image = made.image;
	vk::ExportMemoryAllocateInfo exported {};
	exported.handleTypes = kDmaBuf;
	exported.pNext       = &dedicated;
	vk::MemoryAllocateInfo allocate {};
	allocate.pNext           = &exported;
	allocate.allocationSize  = requirements.size;
	allocate.memoryTypeIndex = type;
	if (type == types.memoryTypeCount || device.allocateMemory(&allocate, nullptr, &made.memory) != vk::Result::eSuccess ||
	    device.bindImageMemory(made.image, made.memory, 0) != vk::Result::eSuccess) {
		FreeScanOutImage(graphics, &made);
		return false;
	}
	made.bytes = requirements.size;
	*out       = made;
	return true;
}

DirectSurface SurfaceOf(GraphicContext& graphics, const ScanOutImage& image, vk::Extent2D extent) {
	DirectSurface          surface {.dmabuf_fd = -1, .offset = 0, .width = extent.width, .height = extent.height, .stride = 0, .depth = 0};
	vk::MemoryGetFdInfoKHR get {};
	get.memory     = image.memory;
	get.handleType = kDmaBuf;
	if (graphics.device.getMemoryFdKHR(&get, &surface.dmabuf_fd) != vk::Result::eSuccess) {
		surface.dmabuf_fd = -1;
		return surface;
	}
	const vk::ImageSubresource plane {vk::ImageAspectFlagBits::eMemoryPlane0EXT, 0, 0};
	const auto                 layout = graphics.device.getImageSubresourceLayout(image.image, plane);
	surface.offset = layout.offset;
	surface.stride = static_cast<uint32_t>(layout.rowPitch);
	return surface;
}

bool ImportScanOutImage(GraphicContext& graphics, int fd, uint64_t offset, uint64_t size, vk::Extent2D extent, vk::Format format,
                        vk::ImageUsageFlags usage, ScanOutImage* out, ScanOutError* error) {
	const auto device = graphics.device;
	// The pitch that RADV computes for the layout at 4 bytes a pixel: blocks of 128 pixels (it must match exactly).
	vk::SubresourceLayout plane {};
	plane.offset   = offset;
	plane.rowPitch = static_cast<uint64_t>((extent.width + 127u) & ~127u) * 4u;
	vk::ImageDrmFormatModifierExplicitCreateInfoEXT modifier {};
	modifier.drmFormatModifier           = kScanOutModifier;
	modifier.drmFormatModifierPlaneCount = 1;
	modifier.pPlaneLayouts               = &plane;
	vk::ExternalMemoryImageCreateInfo external {};
	external.handleTypes = kDmaBuf;
	external.pNext       = &modifier;
	const auto   info    = InfoOf(extent, format, usage, &external);
	ScanOutImage made;
	const auto   fails = [&](const char* what, int code) {
		*error = {what, code};
		FreeScanOutImage(graphics, &made);
		return false;
	};
	if (const auto r = device.createImage(&info, nullptr, &made.image); r != vk::Result::eSuccess) {
		return fails("vkCreateImage with the modifier", static_cast<int>(r));
	}
	const auto     requirements = device.getImageMemoryRequirements(made.image);
	const auto     properties   = device.getMemoryFdPropertiesKHR(kDmaBuf, fd);
	const uint32_t types = properties.result == vk::Result::eSuccess ? properties.value.memoryTypeBits & requirements.memoryTypeBits : 0u;
	if (types == 0 || requirements.size > size) {
		return fails("memory types / size", static_cast<int>(types));
	}
	const int own = ::dup(fd); // the import takes ownership
	if (own < 0) {
		return fails("dup", errno);
	}
	vk::MemoryDedicatedAllocateInfo dedicated {};
	dedicated.image = made.image;
	vk::ImportMemoryFdInfoKHR import {};
	import.handleType = kDmaBuf;
	import.fd         = own;
	import.pNext      = &dedicated;
	vk::MemoryAllocateInfo allocate {};
	allocate.pNext           = &import;
	allocate.allocationSize  = size;
	allocate.memoryTypeIndex = static_cast<uint32_t>(std::countr_zero(types));
	if (const auto r = device.allocateMemory(&allocate, nullptr, &made.memory); r != vk::Result::eSuccess) {
		::close(own);
		return fails("vkAllocateMemory (dma-buf import)", static_cast<int>(r));
	}
	if (device.bindImageMemory(made.image, made.memory, 0) != vk::Result::eSuccess) {
		return fails("vkBindImageMemory", 0);
	}
	made.bytes = size;
	*out       = made;
	return true;
}

} // namespace Libs::Graphics
