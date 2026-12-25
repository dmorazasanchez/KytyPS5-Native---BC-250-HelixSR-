#include "graphics/picture/framegen/fsr3/importedGuides.h"

#include <unistd.h>

#include <bit>

namespace Picture::FrameGen::Fsr3 {

bool ImportedGuides::Ready() {
	uint64_t  size = 0, now = 0;
	const int fd = source.buffer_fd(&size, &now);
	if (fd < 0) return false;
	if (buffer && now == generation) {
		::close(fd);
		return true;
	}
	if (!g.dma_buf_import_enabled) {
		::close(fd);
		health.Fail("the Vulkan device cannot import DMA-BUFs");
		return false;
	}
	if (buffer) {
		WaitIdle(g);
		Free();
	}
	if (!Import(fd, size)) return false;
	generation = now;
	Report("guide buffer imported: %llu MiB\n", static_cast<unsigned long long>(size >> 20u));
	return true;
}

bool ImportedGuides::Import(int fd, uint64_t size) {
	constexpr auto kDmaBuf = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;

	vk::ExternalMemoryBufferCreateInfo external {};
	external.handleTypes = kDmaBuf;
	vk::BufferCreateInfo info {};
	info.pNext            = &external;
	info.size             = size;
	info.usage            = usage;
	info.sharingMode      = vk::SharingMode::eExclusive;
	const auto new_buffer = g.device.createBuffer(info);
	if (new_buffer.result != vk::Result::eSuccess) {
		::close(fd);
		health.Fail("guide buffer: no buffer for the import");
		return false;
	}
	const auto     needs      = g.device.getBufferMemoryRequirements(new_buffer.value);
	const auto     properties = g.device.getMemoryFdPropertiesKHR(kDmaBuf, fd);
	const uint32_t types      = properties.result == vk::Result::eSuccess ? properties.value.memoryTypeBits & needs.memoryTypeBits : 0u;
	if (types == 0) {
		::close(fd);
		g.device.destroyBuffer(new_buffer.value);
		health.Fail("guide buffer: no importable memory type");
		return false;
	}
	vk::ImportMemoryFdInfoKHR import {};
	import.handleType = kDmaBuf;
	import.fd         = fd; // the memory owns it once it is allocated
	vk::MemoryAllocateInfo allocate {};
	allocate.pNext           = &import;
	allocate.allocationSize  = needs.size;
	allocate.memoryTypeIndex = static_cast<uint32_t>(std::countr_zero(types));
	const auto new_memory    = g.device.allocateMemory(allocate);
	if (new_memory.result != vk::Result::eSuccess) {
		::close(fd);
		g.device.destroyBuffer(new_buffer.value);
		health.Fail("guide buffer: its memory could not be imported");
		return false;
	}
	if (g.device.bindBufferMemory(new_buffer.value, new_memory.value, 0) != vk::Result::eSuccess) {
		g.device.freeMemory(new_memory.value);
		g.device.destroyBuffer(new_buffer.value);
		health.Fail("guide buffer: its memory could not be bound");
		return false;
	}
	buffer = new_buffer.value;
	memory = new_memory.value;
	return true;
}

void ImportedGuides::Free() {
	if (buffer) g.device.destroyBuffer(buffer);
	if (memory) g.device.freeMemory(memory);
	buffer = nullptr;
	memory = nullptr;
}

} // namespace Picture::FrameGen::Fsr3
