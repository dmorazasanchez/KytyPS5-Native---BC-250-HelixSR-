// The pictures the presenter shows: the frames a flip is copied into, frame generation's output among them, and their pool.
#pragma once
#include "common/common.h"
#include "common/threads.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/picture/framegen/spareFrames.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/window/displaySource.h"
#include "graphics/presentation/window/scanOutImage.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace Libs::Graphics {

class CommandScheduler;
class FrameDisplay;
class LentFrames;

struct Presenter::Frame {
	VulkanImage   image;
	vk::ImageView view         = nullptr;
	uint64_t      present_tick = 0;
	uint64_t      last_acquire = 0; // the pool's acquisition count when this frame was last handed out
	bool          busy         = false;
	uint32_t      source_flags = 0;
	bool          blank        = false;
	uint64_t      fg_boundary  = 0; // frame generation: the boundary whose guides are this frame's (SetFrameGuides)
	// Changes each time the frame leaves the pool: tells a prepared frame from a later one in the same object.
	uint64_t      serial       = 0;

	// Direct presentation (frameDisplay.h): while frame generation is on, `image` is one that the display reads as it is.
	FrameDisplay* screen  = nullptr; // null: there is no such display
	ScanOutImage  scan_out;          // `image` is this one, else it has an allocation of its own
	uint32_t      display = 0;       // the display's buffer of it; 0: none
	uint32_t      shown   = 0;       // flips that the display has not given back (FramePool's lock)
	LentFrames*   lender  = nullptr; // it is a display buffer of the title's (lentFrames.h) and none of the pool's; `image` and `display` are that one
	uint64_t      loan_address = 0;  // when `lender != nullptr`: guest VA of the title's display buffer
	uint64_t      loan_size    = 0;  // when `lender != nullptr`: byte size of the title's display buffer

	[[nodiscard]] bool IsHdr() const { return (source_flags & 4u) != 0; }
	[[nodiscard]] bool IsLinear() const { return (source_flags & 8u) != 0; }
	void Configure(GraphicContext& graphics, vk::Extent2D extent, vk::Format format);
	void FreeImage(GraphicContext& graphics); // the GPU and the display are done with it; the next Configure makes another
	void EnsureView(GraphicContext& graphics);
	void Transit(vk::CommandBuffer command, vk::ImageLayout layout, vk::AccessFlags2 access);
	// The frame's pixels from a linear buffer (DisplaySource::Detile).
	void UploadFrom(CommandBuffer& command, const DisplayUpload& upload);
	// The same picture in this frame's format, by a blit (the red and blue of a 10-bit format change places).
	void ConvertFrom(CommandBuffer& command, Frame& source);
	// KYTY_PRESENT_TILED_IMPORT: the frame's pixels copied from the display buffer imported as a tiled image.
	void CopyFromTiled(CommandBuffer& command, vk::Image source, vk::Extent2D extent, bool fresh);
	// KYTY_PRESENT_DCC_IMPORT: the frame's pixels copied from the display buffer imported with its DCC.
	void CopyFromDcc(CommandBuffer& command, vk::Image source, vk::Extent2D extent, uint32_t queue_family);
	void Clear(CommandBuffer& command, const vk::ClearColorValue& color);
};

class FramePool final {
public:
	FramePool(WindowContext& window, CommandScheduler& scheduler);
	~FramePool();
	KYTY_CLASS_NO_COPY(FramePool);

	void       Initialize(uint32_t count, vk::Format format);
	void       SetFormat(vk::Format format);
	vk::Format GetFormat();

	Presenter::Frame* Acquire(vk::Extent2D extent, vk::Format format);
	void              Release(Presenter::Frame* frame); // (one that is lent goes back to its lender)

	// Frames can be shown by `display` as they are; null: no more, and it has given back all it had.
	void SetDisplay(FrameDisplay* display);
	// The display has the frame, once more, until it is returned. A frame that is released meanwhile goes round again only then. Returned: any thread.
	void Given(Presenter::Frame& frame);
	void Returned(Presenter::Frame& frame);
	// Frame generation is off: those that nobody uses need not be pictures that the display reads (its memory is small).
	void FreeScanOut();

	// Frame generation has made its generator, or freed it: what the pool has more by then goes back, a frame at a time as they are free.
	void FrameGenBegan();
	void FrameGenEnded();

private:
	size_t            Images() const; // frames that have one; m_mutex is held
	void              UnlockAndFree(Presenter::Frame& frame); // m_mutex goes, and the frame, if neither the presenter nor the display has it any more
	void              FreeImage(Presenter::Frame& frame);
	Presenter::Frame& Add(); // a new free frame, the last of m_free

	// With KYTY_FRAMEPOOL_GROW, the pool grows past a free frame still being presented only up to this many frames;
	// beyond it Acquire waits for that presentation, as it always does with the setting off.
	static constexpr size_t kGrowCap = 5;

	WindowContext&                                 m_window;
	CommandScheduler&                              m_scheduler;
	Common::Mutex                                  m_mutex;
	std::vector<std::unique_ptr<Presenter::Frame>> m_frames;
	std::vector<Presenter::Frame*>                 m_free;
	vk::Format                                     m_format = vk::Format::eUndefined;
	uint64_t                                       m_acquisitions = 0;
	uint64_t                                       m_serial       = 0;
	Picture::FrameGen::SpareFrames                 m_spare;
	FrameDisplay*                                  m_display = nullptr;
};

} // namespace Libs::Graphics
