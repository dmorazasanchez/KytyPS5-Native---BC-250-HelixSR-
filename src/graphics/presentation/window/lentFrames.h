// The title's own display buffers as frames of the presenter. With frame generation on, a flip's picture is read and shown where the title drew it, as the PS5's
// display engine shows it: nothing copies it. The title has to keep out of the buffer for as long, so it hears when everyone is done with it.
#pragma once
#include "common/common.h"
#include "common/threads.h"
#include "graphics/presentation/window/presenterFrames.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace Libs::Graphics {

class LentFrames final {
public:
	struct Loan {
		uint32_t     buffer  = 0; // the display's name of it (DirectPresenter::AddBuffer), which is never another's
		uint64_t     flip    = 0; // not 0
		uint64_t     address = 0;
		uint64_t     size    = 0;
		vk::Extent2D extent {};
		vk::Format   format = vk::Format::eUndefined; // 4 bytes a pixel
	};

	// `scheduler`: whose submissions read them.
	LentFrames(GraphicContext& graphics, CommandScheduler& scheduler): m_graphics(graphics), m_scheduler(scheduler) {}
	~LentFrames(); // nobody uses one any more, but for the GPU
	KYTY_CLASS_NO_COPY(LentFrames);

	// Any thread. False once one could not be read where it is.
	[[nodiscard]] bool Work() const { return !m_failed.load(std::memory_order_relaxed); }

	// The buffer, which the GPU is done drawing, as a frame of the caller's. It goes round like one of the pool's and back with FramePool::Release. Null: it is
	// out still, or cannot be read where it is.
	[[nodiscard]] Presenter::Frame* Lend(const Loan& loan);
	// `back(flip)`: that loan is over, on whatever thread found it so. When this returns no call of the one before is in progress.
	void SetBack(std::function<void(uint64_t flip)> back);
	void Forget(uint32_t buffer); // it is no display buffer any more

	// The pool: neither the presenter nor the display has the frame any more.
	void Over(Presenter::Frame& frame);
	// Every vblank: those that the GPU was still reading then.
	void Tick() {
		if (m_reading.load(std::memory_order_relaxed)) Settle();
	}

private:
	struct Lent {
		Presenter::Frame frame;
		uint32_t         buffer = 0;     // 0: none, it can become another's
		uint64_t         flip   = 0;     // 0: it is not out
		bool             over   = false; // it is, but only the GPU may still read it
		bool             gone   = false; // Forget
	};
	bool Import(Lent& lent, const Loan& loan);
	void Free(Lent& lent);
	void Settle(); // ends the loans that are over

	GraphicContext&                    m_graphics;
	CommandScheduler&                  m_scheduler;
	Common::Mutex                      m_mutex;
	std::vector<std::unique_ptr<Lent>> m_lent; // (none goes: the presenter may look at a frame that it had, by its serial)
	uint64_t                           m_serial = 0;
	std::atomic<bool>                  m_reading {false}; // one is over and not back
	std::atomic<bool>                  m_failed {false};
	bool                               m_told = false;
	Common::Mutex                      m_back_mutex;
	std::function<void(uint64_t)>      m_back;
};

} // namespace Libs::Graphics
