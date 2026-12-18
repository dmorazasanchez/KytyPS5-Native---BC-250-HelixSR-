#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_PRESENTSOURCE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_PRESENTSOURCE_H_

#include <cstddef>
#include <cstdint>

// How a flip's display buffer reaches the presenter's frame image in native primary mode (pure decisions, tested in
// VideoOutVrrTests). The texture-cache path records five full-screen passes on the graphics queue: mirror copy of the
// exported buffers, detile, upload into a texture-cache image, copy into the frame, blit to the swapchain.
// KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD=1 (existing) detiles the mirror straight into the frame: passes 3 and 4 go.
// KYTY_PRESENT_DIRECT_DETILE=1 (Etisare bafc810e, adapted) also reads the display buffer in place when it is one piece
// of one exported buffer: pass 1 goes too. Multi-detile additionally accepts up to eight 32-bit fragments. Both act only on native EOP flips (the GPU work that wrote the buffer has
// ended) of buffers CanUploadNativeVideoOut accepts (uncompressed, one sample, layer and level, render-target tiling,
// no channel conversion: frame generation's A2R10G10B10 swap and DCC buffers keep the texture-cache path), never for
// the headset, and only while the renderer's current command buffer is the one being recorded.
namespace Libs::Graphics::PresentSource {

enum class Path { TextureCache, Mirror, InPlace };

// "1" on; anything else (unset, "0", malformed) off.
[[nodiscard]] constexpr bool ParseSwitch(const char* setting) {
	return setting != nullptr && setting[0] == '1' && setting[1] == '\0';
}

[[nodiscard]] constexpr Path Choose(bool direct_upload, bool direct_detile, bool native_eop, bool headset,
                                    bool can_upload, bool on_current_buffer) {
	if ((!direct_upload && !direct_detile) || !native_eop || headset || !can_upload || !on_current_buffer) {
		return Path::TextureCache;
	}
	return direct_detile ? Path::InPlace : Path::Mirror;
}

// The display buffer [vaddr, vaddr + size) can be read in place: one piece, holding all of it, inside its buffer
// (the detile's source barrier covers [bo_offset, bo_offset + size)). Otherwise the mirror gathers the pieces.
[[nodiscard]] constexpr bool InPlace(size_t pieces, uint64_t bo_size, uint64_t bo_offset, uint64_t len, uint64_t size) {
	return pieces == 1 && size != 0 && len >= size && bo_offset <= bo_size && size <= bo_size - bo_offset;
}

} // namespace Libs::Graphics::PresentSource

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_PRESENTSOURCE_H_
