#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_PRESENTER_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_PRESENTER_H_

#include "common/common.h"

#include <functional>
#include <memory>
#include <span>

namespace Libs::VideoOut {
struct FixedVblank; // fixedVblank.h
} // namespace Libs::VideoOut

namespace Libs::Graphics {

class CommandBuffer;
class DirectPresenter;
class RenderContext;
struct ImageInfo;
struct WindowContext;

// What a flip of the headset port shows: one picture for both eyes, or the left eye's in the left half and the
// right eye's in the right one. None: a flip of another port.
enum class HeadsetPicture { None, Flat, SideBySide };

class Presenter final {
public:
	struct Frame;
	struct Layer {
		Frame* frame;
		int    bus;
		bool   premultiplied_alpha;
	};

	explicit Presenter(WindowContext& window);
	~Presenter();
	KYTY_CLASS_NO_COPY(Presenter);

	[[nodiscard]] Frame&         PrepareFrame(CommandBuffer& command, const ImageInfo& info,
	                                          uint64_t video_out_format, HeadsetPicture headset);
	[[nodiscard]] Frame&         PrepareBlankFrame(uint32_t width, uint32_t height, bool opaque,
	                                               CommandBuffer* producer = nullptr);
	[[nodiscard]] bool           PresentLastFrame();
	[[nodiscard]] bool           IsHdrSupported() const noexcept;
	[[nodiscard]] bool           NeedsSystemOverlayRefresh() const noexcept;
	[[nodiscard]] RenderContext& Renderer() const noexcept;
	// GPU thread, right after the command buffer that holds `frame`'s copy was submitted; takes present_mutex.
	// Draws the swapchain image of a main-layer flip that is still to be shown, so that its pass is queued
	// with the copy; Present then only hands the image over.
	void                         RenderAhead(Frame& frame);
	// Whether PrepareFrame would read this surface on the GPU (in place, as the native path rendered it),
	// not through the CPU.
	[[nodiscard]] bool           SourceOnGpu(const ImageInfo& info) const;
	void                         Present(Frame& frame);
	void                         Present(std::span<const Layer> layers);
	// VideoOut PresentThread: shows the picture of frame generation at 2x that is due now, a generated one or a real one (with VRR when PendingFrameIn
	// says so). True when one was presented.
	[[nodiscard]] bool           PresentPendingFrame();
	// The same at a fixed refresh rate, at every tick before its flip. True: a real frame was presented and the flip waits for the next tick (KYTY_FRAMEGEN_PACE=0).
	[[nodiscard]] bool           FixedRefresh(const VideoOut::FixedVblank& at);
	// ... and between ticks: seconds until the display has a refresh for a waiting picture, +inf when none waits.
	[[nodiscard]] double         PendingSlotIn();
	// VideoOut PresentThread, VRR path (it has no ticks between flips): seconds until the real frame a generated frame
	// went ahead of is due, +inf when none is waiting or its time is not paced
	// (cadenceSwitches.h KYTY_FRAMEGEN_PACE; at the dynamic cadence never). Due: PresentPendingFrame then shows it, with no vblank for the title.
	// min_frame: the display's shortest frame (Vrr::Timing::min_frame, 0 when not known); the real frame then stays at
	// least that long behind the generated one.
	[[nodiscard]] double         PendingFrameIn(double min_frame);
	// VideoOut PresentThread, every vblank after its flips, whatever frame generation does: the generator goes here when it has to. The dynamic
	// cadence presents what this vblank shows (a queued real frame or one generated between two). True when it presented.
	[[nodiscard]] bool           FrameGenTick();
	// FSR 3 dynamic frame generation holds the real frames for FrameGenTick (VideoOut's VRR path then gives it a
	// vblank every period instead of one per flip).
	[[nodiscard]] bool           FrameGenDynamic();
	void                         ClearLayer(int bus);

	// Frame generation with direct presentation: a flip's picture stays in the title's buffer, where the generator reads it and the display shows it
	// (window/lentFrames.h). Any thread, no lock taken: whether flips go this way now.
	[[nodiscard]] bool           LendsBuffers() const noexcept;
	// GPU thread, with none of VideoOut's locks held. The buffer `info`, which the display knows as `buffer` (Direct), as the frame of the flip `flip`. The
	// title must not draw into it until `back(flip)` of SetLentBack. Null: the flip is copied (PrepareFrame). A frame that was lent is presented or
	// discarded with none of VideoOut's locks held: `back` may be called there and then.
	[[nodiscard]] Frame*         LendFrame(const ImageInfo& info, uint64_t video_out_format, uint32_t buffer, uint64_t flip);
	void                         SetLentBack(std::function<void(uint64_t flip)> back); // on any thread; none: no call of it is in progress afterwards
	void                         ForgetLent(uint32_t buffer); // it is no display buffer any more

	// Frame generation: the native upscaler boundary whose guides belong to `frame` (0: not known; kNoGuides: it has none).
	void                         SetFrameGuides(Frame& frame, uint64_t boundary);
	void                         Discard(Frame& frame);
	// KYTY_FRAME_LEDGER=stamp, GPU thread: small squares of `frame`'s picture (graphics/picture/ledger/stamp.h, the ways `ways`), copied by
	// `command` behind the frame's own copy. Those of earlier flips that the GPU has finished are handed to StampRead first. Nobody waits;
	// what became of this flip's goes to StampCopied.
	void                         ReadStamp(CommandBuffer& command, Frame& frame, uint64_t request, uint32_t ways);

	// Direct scan-out flips (window/directPresent.h). Null when unavailable: KYTY_DIRECT_PRESENT not 1,
	// not an X11 window, or the X server cannot take the display buffers.
	[[nodiscard]] DirectPresenter* Direct() const noexcept;
	// Any thread, lock-free: a direct flip completed as FLIP. Any Vulkan present resets the streak.
	void OnDirectShown() noexcept;
	// VideoOut PresentThread, every tick; takes present_mutex. Draws the overlays for the display's second plane
	// (DrawsOverDirect). Once direct flips have run for about half a second with no overlay to draw into the
	// frame, the Vulkan swapchain is released, which ends the gamescope WSI layer's override of the window's
	// content and frees its images. The next Vulkan present (fallback flip) creates it again.
	void MaintainDirect();
	// Any thread, lock-free: the frame counter, the menu, messages and other overlays have a display plane of their own
	// over direct flips (window/hudPlane.h), so they are no reason for a Vulkan present.
	[[nodiscard]] bool DrawsOverDirect() const noexcept;
	// Frame generation is on, or holds a frame that is still to be shown after it went off: a flip must not pass it.
	// May take present_mutex.
	[[nodiscard]] bool HoldsFrames();
	// Any thread; takes present_mutex. Makes `frame` the main layer without presenting it, so the next
	// PresentLastFrame draws it under the system overlay. The previous main-layer frame goes back to the pool.
	void SetMainLayer(Frame& frame);
	// True once a swapchain was created in HDR10 this session; direct flips are off from then on.
	[[nodiscard]] bool HdrSwapchainEverUsed() const noexcept;

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};
// Whether the Vulkan presentation is HDR10 (PQ) now: the last swapchain made (any thread). The Home menu's status line
// and the plan file read it (gaps.md G38).
[[nodiscard]] bool PresentationHdr() noexcept;

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_PRESENTER_H_
