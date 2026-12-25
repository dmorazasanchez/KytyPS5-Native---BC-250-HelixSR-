// The presenter and the game as the native-motion generator sees them, for its tests, over the fake device.
#pragma once
#include "generators/fakeVulkan.h"
#include "graphics/picture/framegen/native/generator.h"

#include <memory>
#include <string>

namespace GeneratorTests {

namespace NativeMotion = Picture::FrameGen::NativeMotion;

// One world at a time.
struct NativeMotionWorld {
	explicit NativeMotionWorld(long fail_at = 0);
	~NativeMotionWorld(); // the generator goes; every guide set has to be back

	// ---- The game's next frame
	vk::Extent2D size {3840, 2160}, guides {1280, 720}, hudless {3840, 2160};
	vk::Format   format     = vk::Format::eA2B10G10R10UnormPack32;
	float        mv_scale   = 1.0f, jitter = 0.25f;
	uint64_t     motion_at  = 8192; // in the guide buffer
	bool         has_guides = true, hud_free = true, cut = false, pq = false;

	bool Next(); // one real frame, as the driver gives it. True: a generated one to show
	void Skip(); // a frame of the game's that never comes to the generator
	void Pause() { m_generator->Reset(); }

	// ---- What came of it
	bool        off = false; // the player's status
	std::string why;
	int         told_running = 0, told_unusable = 0; // (the last: frames)
	int         Held() const;                        // guide sets taken and not given back

private:
	Libs::Graphics::GraphicContext           m_graphics;
	Picture::FrameGen::Errands               m_errands {[this] { m_errands.Turn(); }};
	std::unique_ptr<NativeMotion::Generator> m_generator;
	uint64_t                                 m_tick = 0;
};

} // namespace GeneratorTests
