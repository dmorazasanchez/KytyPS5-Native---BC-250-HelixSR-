// The guide buffer in the presenter's Vulkan: the memory the native GPU path writes the game's depth, motion and HUD-less pictures into,
// imported as a DMA-BUF to copy from.
#pragma once
#include "graphics/picture/framegen/fsr3/images.h"
#include "graphics/picture/framegen/fsr3/report.h"

namespace Picture::FrameGen::Fsr3 {

class ImportedGuides {
public:
	// `usage`: what the generator reads it as.
	ImportedGuides(GraphicContext& graphics, const GuideSource& source, Health& health, vk::BufferUsageFlags usage = vk::BufferUsageFlagBits::eTransferSrc)
	    : g(graphics), source(source), health(health), usage(usage) {}

	[[nodiscard]] bool Ready(); // imports it at first, and again when another has taken its place. False: none yet, or it cannot be (Health)
	vk::Buffer         Buffer() const { return buffer; }
	void               Free(); // once the GPU is idle

private:
	bool Import(int fd, uint64_t size); // takes the descriptor

	GraphicContext&    g;
	const GuideSource& source;
	Health&            health;
	const vk::BufferUsageFlags usage;
	vk::Buffer         buffer     = nullptr;
	vk::DeviceMemory   memory     = nullptr;
	uint64_t           generation = 0;
};

} // namespace Picture::FrameGen::Fsr3
