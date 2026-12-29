// Vulkan images in the layout that the PS5's GPU draws a display buffer in, and that the display reads as it is: what is drawn into one, or is in one of the
// title's, reaches the screen without a copy.
#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_SCANOUTIMAGE_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_SCANOUTIMAGE_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>

namespace Libs::Graphics {

struct DirectSurface;
struct GraphicContext;

// Its DRM format modifier: AMD's GFX10 SW_64KB_R_X with PIPE_XOR_BITS 4, without compression (as directPresent.cpp shows display buffers).
inline constexpr uint64_t kScanOutModifier = 0x0200000000801b02ull;

struct ScanOutImage {
	vk::Image        image  = nullptr;
	vk::DeviceMemory memory = nullptr;
	uint64_t         bytes  = 0;
};

// Bytes a 4-byte-per-pixel SW_64KB_R_X scan-out image takes (128x128 pixel tiles).
[[nodiscard]] constexpr uint64_t EstimateScanOutBytes(vk::Extent2D extent) {
	const uint64_t w = (static_cast<uint64_t>(extent.width) + 127u) & ~uint64_t {127};
	const uint64_t h = (static_cast<uint64_t>(extent.height) + 127u) & ~uint64_t {127};
	return w * h * 4u;
}

// Hardware VRAM available for pinned display scan-out (bytes); 0 when unknown. On APUs this is the real
// VRAM carve-out (e.g. 512 MiB on BC-250), not the unified Vulkan DEVICE_LOCAL heap which includes GTT.
[[nodiscard]] uint64_t ScanOutVramSize(const GraphicContext& graphics);

// What went wrong, for a log line.
struct ScanOutError {
	const char* what = "";
	int         code = 0;
};

// Whether the device can make them (vulkanWindow.cpp: with KYTY_DIRECT_PRESENT or KYTY_PRESENT_TILED_IMPORT).
[[nodiscard]] bool CanMakeScanOutImages(const GraphicContext& graphics);

// A new one, in VRAM: the display reads nothing else. False: there is none, and nothing is left of it.
[[nodiscard]] bool MakeScanOutImage(GraphicContext& graphics, vk::Extent2D extent, vk::Format format, vk::ImageUsageFlags usage, ScanOutImage* out);
// What the display has to know of it (DirectPresenter::AddBuffer), but for `depth`. Its descriptor is the caller's to close; -1: it cannot be shared.
[[nodiscard]] DirectSurface SurfaceOf(GraphicContext& graphics, const ScanOutImage& image, vk::Extent2D extent);

// One around pixels that are there already: `extent`, `offset` bytes into the dma-buf `fd` (which stays the caller's) of `size` bytes, 4 bytes a pixel. It is
// in the UNDEFINED layout: the first barrier may start from that and keeps the pixels, for the layout has nothing beside them.
[[nodiscard]] bool ImportScanOutImage(GraphicContext& graphics, int fd, uint64_t offset, uint64_t size, vk::Extent2D extent, vk::Format format,
                                      vk::ImageUsageFlags usage, ScanOutImage* out, ScanOutError* error);

void FreeScanOutImage(GraphicContext& graphics, ScanOutImage* image);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_SCANOUTIMAGE_H_
