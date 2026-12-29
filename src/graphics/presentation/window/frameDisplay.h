// The presenter's frames on the display as they are: frame generation's pictures, and the title's between them. Their images are made so that the display
// reads them (scanOutImage.h), so nothing draws them into a swapchain, and one that the GPU still works on goes too: the display waits for it by itself.
#pragma once
#include "common/common.h"
#include "common/threads.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/window/gamescopeDirect.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

namespace Libs::Graphics {

class CommandScheduler;
class FramePool;
struct GraphicContext;

class FrameDisplay final: private GamescopeDirect::Listener {
public:
	// `scheduler`: whose submissions draw the frames, its timeline shared. `shown`: a frame has appeared, on the display's thread.
	FrameDisplay(GraphicContext& graphics, CommandScheduler& scheduler, FramePool& frames, GamescopeDirect& display, std::function<void()> shown);
	~FrameDisplay(); // every frame is back
	KYTY_CLASS_NO_COPY(FrameDisplay);

	// Any thread. Whether frames of this kind are to be made for it.
	[[nodiscard]] bool Takes(vk::Extent2D extent, vk::Format format) const;
	// Any thread. True once scan-out frame allocation failed. Temporary pressure alone leaves the display usable.
	[[nodiscard]] bool Failed() const { return m_failed.load(std::memory_order_relaxed); }
	// Any thread. Whether another scan-out frame of `extent` fits within the VRAM budget.
	[[nodiscard]] bool HasRoom(vk::Extent2D extent) const;
	// The image of a frame that has none, whose user has it. False: there is no memory for it that the display reads, and Takes says no from now on.
	[[nodiscard]] bool Make(Presenter::Frame& frame, vk::Extent2D extent, vk::Format format, vk::ImageUsageFlags usage);
	void               Forget(Presenter::Frame& frame); // its image goes

	// The frame is shown next, at the display's next refresh or, where that follows the pictures (`varies`), as soon as it can be. The submission `tick`
	// draws it. The pool has it again once the display lets go of it, and not before (FramePool::Given). False: the display does not take it.
	[[nodiscard]] bool Show(Presenter::Frame& frame, uint64_t tick, bool varies);
	// Every vblank; `now` in seconds. A display that has not answered for a while, though it could have, is not asked again, and the frames it has are the
	// pool's.
	void Watch(double now);

private:
	struct Out {
		Presenter::Frame* frame;
		bool              shown; // or passed over
	};
	bool               Take(Presenter::Frame& frame); // out of m_out; false: it is not there
	[[nodiscard]] bool Owes() const; // the display has something to answer. The last picture stays on the screen until there is another one. Under m_mutex.

	void Completed(uint64_t token, DirectCompleteMode mode) override;
	void Idle(uint64_t token) override;

	GraphicContext&       m_graphics;
	CommandScheduler&     m_scheduler;
	FramePool&            m_frames;
	GamescopeDirect&      m_display;
	std::function<void()> m_shown;
	uint32_t              m_timeline = 0; // the scheduler's, there
	uint64_t              m_budget   = 0; // max scan-out VRAM bytes held by FramePool frames
	std::atomic<bool>     m_failed {false};
	bool                  m_reported_budget = false; // under m_mutex

	mutable Common::Mutex m_mutex;
	uint64_t              m_bytes    = 0; // scan-out VRAM bytes reserved/held by live FramePool frames
	std::vector<Out>      m_out;          // what the display has, in order
	uint64_t         m_tick     = 0;     // the last submission that draws one of them
	bool             m_answered = false; // since the last Watch, or it owed nothing
	double           m_heard    = 0;     // the last Watch for which that was so
};

} // namespace Libs::Graphics
