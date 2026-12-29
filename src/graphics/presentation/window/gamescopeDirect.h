#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_GAMESCOPEDIRECT_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_GAMESCOPEDIRECT_H_

#include "common/common.h"
#include "graphics/presentation/window/directPresent.h"

#include <cstdint>
#include <memory>

namespace Libs::Graphics {

// Direct presentation as a Wayland client of gamescope itself, without Xwayland in between: the title's display
// buffer takes the place of the X11 window's content (gamescope_swapchain, what gamescope's own Vulkan layer uses)
// and gamescope puts it on a display plane. Against the X11 way (directPresent.cpp):
//  - every channel order the display reads is taken, not only the ones X has a depth for ("red first" is what most
//    titles flip);
//  - the display gets a flip at the moment planned for it (set_present_timing), once the one before it has stood its
//    time, as the PS5's flip queue does, so nothing here waits for a vblank; flipPacer.h plans it;
//  - explicit sync: a buffer is the title's again at the moment the display lets go of it;
//  - what Kyty draws over the game (frame counter, menu, messages) has a display plane of its own, the HUD below, as
//    the PS5's system software has: the game's picture stays untouched and nothing is copied or blended by the GPU.
// The protocol is gamescope's own and may change: whatever is missing at the start means the X11 or the Vulkan way.
class GamescopeDirect final {
public:
	// `window`: SDL's X11 window. Null outside gamescope, or when a part of it is missing (one line says which).
	static std::unique_ptr<GamescopeDirect> Create(uint32_t window);
	~GamescopeDirect(); // stops the event thread, disconnects
	KYTY_CLASS_NO_COPY(GamescopeDirect);

	// Seconds. gamescope answers every flip, also while the window is covered or the display is set up anew. Longer than this and it never will.
	static constexpr double kPatience = 2.0;

	// As DirectPresenter's.
	void                  SetCallbacks(DirectPresentCallbacks callbacks);
	[[nodiscard]] bool    Usable() const;
	void                  Disable(const char* why);
	[[nodiscard]] uint8_t FormatFor(uint64_t video_out_pixel_format) const; // kDirect..., 0: the display does not take it
	[[nodiscard]] bool    WindowIs(uint32_t width, uint32_t height) const;
	uint32_t              AddBuffer(const DirectSurface& surface);
	void                  RemoveBuffer(uint32_t buffer);

	// Told of flips that are not VideoOut's (which SetCallbacks is for), on the event thread: of each one Completed and then
	// Idle, whatever happens. No locks are held but its own.
	class Listener {
	public:
		virtual void Completed(uint64_t token, DirectCompleteMode mode) = 0;
		virtual void Idle(uint64_t token)                               = 0;

	protected:
		~Listener() = default;
	};
	// A flip.
	struct Picture {
		uint32_t buffer = 0;
		uint64_t token  = 0;
		// It is shown once the one before it has been on the display for so long (0: at the next refresh). `varies`: the
		// display follows the pictures (VRR), so the time itself counts; otherwise the refresh nearest to it.
		uint64_t hold_ns = 0;
		bool     varies  = false;
		bool     async   = false;
		// The GPU is through with it at this point of a timeline (AddTimeline), and the display waits for that. 0: it is now.
		uint32_t  timeline = 0;
		uint64_t  point    = 0;
		Listener* listener = nullptr;
	};
	// Of a listener's pictures two wait at most, and none for good (StandingLine): when the display falls behind, the oldest of them is not shown.
	bool Present(const Picture& picture);
	void Leave(Listener& listener); // it hears of nothing any more, and no call of it is in progress
	// `syncobj`: a kernel timeline's descriptor, which stays the caller's (MasterSemaphore::Share). 0: it is none.
	uint32_t AddTimeline(int syncobj);

	void                   Yield();         // Kyty's Vulkan swapchain shows the next picture, or has just been given it
	[[nodiscard]] uint64_t LastMsc() const; // the display's count of its refreshes when the last picture appeared
	[[nodiscard]] uint32_t InFlight() const;

	// The HUD plane. Its buffers have premultiplied alpha (DRM_FORMAT_ARGB8888 or DRM_FORMAT_ABGR8888) and any size; the display
	// scales them to the screen. All from one thread at a time.
	[[nodiscard]] bool HudUsable() const;
	[[nodiscard]] bool HudTakes(uint8_t format) const; // kDirect888 [| kDirectRedFirst] | kDirectAlpha
	uint32_t           AddHudBuffer(const DirectSurface& surface);
	void               RemoveHudBuffer(uint32_t buffer);
	// The GPU is done with `buffer`: it goes to the display together with the next flip, so that it never costs the
	// display a refresh of its own (with VRR that would push the next picture back), or with FlushHud.
	void QueueHud(uint32_t buffer);
	void FlushHud(); // no flip is coming (the title is paused or loading)
	void HideHud();
	[[nodiscard]] bool HudQueued() const; // no flip has taken the queued one along yet
	// Whether the display has let go of `buffer` and it does not wait to be shown.
	[[nodiscard]] bool HudBufferFree(uint32_t buffer) const;

private:
	struct Impl;
	explicit GamescopeDirect(std::unique_ptr<Impl> impl);
	std::unique_ptr<Impl> m_impl;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_GAMESCOPEDIRECT_H_
