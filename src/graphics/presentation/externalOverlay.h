#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_EXTERNALOVERLAY_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_EXTERNALOVERLAY_H_

#include "common/common.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>
#include <memory>

namespace Libs::Graphics {

struct GraphicContext;
class CommandScheduler;

// KYTY_EXTERNAL_OVERLAY_SHM=<file>: a picture another program draws into shared memory (Vice Suite's menu, laid out as
// in externalOverlayLayout.h), blended by the presenter over every presented frame. It replaces a window the
// compositor would blend over the game (vs-overlay): no copies through the X server, no compositing of the game's
// frames by gamescope. The presenter keeps its swapchain while something shows, as for the system overlay.
struct ExternalOverlayVisual {
	bool     live;     // something showing (and the writer still running)
	uint32_t seq;      // changes with every new picture: the presenter repaints
	uint32_t elements; // bit i: element i showing
};
// Any thread; cheap (two words of the mapped file). Maps the file the first time it is there.
ExternalOverlayVisual GetExternalOverlayVisual() noexcept;

class ExternalOverlay final {
public:
	explicit ExternalOverlay(GraphicContext& graphics);
	~ExternalOverlay();
	KYTY_CLASS_NO_COPY(ExternalOverlay);

	[[nodiscard]] static bool Configured() noexcept; // KYTY_EXTERNAL_OVERLAY_SHM is set

	// Before recording a present: takes a new picture when there is one and a buffer the GPU no longer reads, and
	// says whether there is anything to draw.
	[[nodiscard]] bool Prepare(CommandScheduler& scheduler);
	// Blends what shows over `target` (eColorAttachmentOptimal; its previous writes made visible by the caller).
	void Record(vk::CommandBuffer command, vk::ImageView target, vk::Extent2D extent, vk::Format format, bool hdr);
	// The tick of the submission that holds the last Record().
	void Submitted(uint64_t tick);
	// Destroys what depends on the swapchain's format (the pipeline). The buffers stay until destruction.
	void ReleaseVulkan();

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_EXTERNALOVERLAY_H_
