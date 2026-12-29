#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_HUDPLANE_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_HUDPLANE_H_

#include "common/common.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/presentation/window/scanOutImage.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>

namespace Libs::Graphics {

struct GraphicContext;
class CommandScheduler;
class GamescopeDirect;

// What Kyty draws over the game (frame counter, menu, messages, another program's overlay) while the game's own
// pictures are on the screen: two transparent pictures of the window's size, which the display blends over the game
// from a plane of its own, as the PS5 does with its system software. Drawn only when something in them changes; the
// game's picture is neither copied nor touched. The presenter owns it; all calls under its present_mutex, but Usable.
class HudPlane final {
public:
	// Draws the overlays into `target` (eColorAttachmentOptimal, transparent). False: there is nothing to show.
	struct Painter {
		std::function<bool(vk::Extent2D)>                                   prepare; // before anything is recorded
		std::function<void(vk::CommandBuffer, vk::ImageView, vk::Extent2D)> record;
		std::function<void(uint64_t)>                                       submitted; // the tick of what was recorded
	};

	HudPlane(GraphicContext& graphics, CommandScheduler& scheduler, GamescopeDirect& display);
	~HudPlane();
	KYTY_CLASS_NO_COPY(HudPlane);

	// Any thread. False: the overlays need the Vulkan presenter.
	[[nodiscard]] bool Usable(vk::Format format) const;

	// Every vblank while the title's own buffers are on the screen. `revision` changes with what the overlays show;
	// `moves`: they are drawn anew every time (an animation, the menu).
	void Tick(vk::Extent2D window, vk::Format format, bool wanted, bool moves, uint64_t revision, const Painter& painter);
	// The Vulkan presenter shows the next picture, with the overlays in it.
	void Hide();

private:
	struct Canvas {
		ScanOutImage  picture;
		vk::ImageView view   = nullptr;
		uint32_t      buffer = 0; // GamescopeDirect's
		uint64_t      tick   = 0; // of the pass that draws it; 0: none under way
	};
	static constexpr uint32_t kNone = ~0u;

	bool Make(vk::Extent2D extent, vk::Format format);
	bool MakeCanvas(Canvas& c, vk::Extent2D extent, vk::Format format);
	void Free();
	void Draw(Canvas& c, const Painter& painter);

	GraphicContext&       m_graphics;
	CommandScheduler&     m_scheduler;
	GamescopeDirect&      m_display;
	std::array<Canvas, 2> m_canvases {};
	vk::Extent2D          m_extent {};
	vk::Format            m_format    = vk::Format::eUndefined;
	uint32_t              m_drawing   = kNone; // on the GPU, or done and waiting for the next flip
	bool                  m_queued    = false; // ... the latter
	double                m_queued_at = 0;
	uint64_t              m_revision  = ~uint64_t {0}; // of what was drawn last
	bool                  m_shown     = false;
	std::atomic<bool>     m_failed {false};
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_HUDPLANE_H_
