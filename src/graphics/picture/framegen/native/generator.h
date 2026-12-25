// Native-motion frame generation, Kyty's own: one picture in the middle of two of the game's, each pixel carried half the way of the game's own motion vectors
// from both sides (nativeMotion.comp). One compute pass and no optical flow, so it costs less GPU time and memory than FSR 3, and what the vectors do not tell it
// does not know. Shadows that stand still on the screen are held (KYTY_FRAMEGEN_NATIVE_LIGHT). Fixed 2x in SDR only.
//
// Depth and motion come from the native GPU path (GuideSource); the motion is read straight from its buffer, so a set is held until the submission that reads it
// is through. With the title's picture without HUD the HUD is taken from the real frame as it is; without one, what does not move on the screen is kept.
//
// All on the presenter's thread, but for the pipelines and images, which an errand of the stage's thread makes (errands.h): until they are there every call
// answers false. What fails for good ends the generator (Failed), and it holds no memory from the next Submitted on.
#pragma once
#include "graphics/picture/framegen/fsr3/front.h"
#include "graphics/picture/framegen/fsr3/images.h"

#include <cstdint>
#include <functional>
#include <memory>

namespace Picture::FrameGen::NativeMotion {

using Fsr3::GraphicContext;
using Fsr3::Target;

struct Setup {
	Fsr3::Front                   front;
	float                         light = 1.0f; // 0 to 1: how much shadows that stand still on the screen are held
	Errands*                      errands = nullptr;
	std::function<bool(uint64_t)> passed; // whether the GPU is through this submission; any thread
};

class Generator final {
public:
	Generator(GraphicContext& graphics, const Setup& setup);
	~Generator(); // waits for the GPU
	Generator(const Generator&)            = delete;
	Generator& operator=(const Generator&) = delete;

	// Step 1, with `real` in TRANSFER_SRC_OPTIMAL: takes this flip's guides and copies what is read. False: nothing to generate with, present `real` alone.
	// Every true must be followed by Record in the same command buffer.
	[[nodiscard]] bool Begin(vk::CommandBuffer command, const Target& real, bool pq);
	// Step 2, with `real` in SHADER_READ_ONLY_OPTIMAL and `output` (same extent and format, storage usage) in GENERAL. True: `output` will hold a frame to show
	// before `real`; false at the start of a history or on an error.
	[[nodiscard]] bool Record(vk::CommandBuffer command, const Target& real, const Target& output);

	void Submitted(uint64_t tick); // after the submission of such a command buffer, whatever was recorded
	void Retire(const std::function<bool(uint64_t)>& done);
	void Reset(); // the next frame starts over

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

} // namespace Picture::FrameGen::NativeMotion
