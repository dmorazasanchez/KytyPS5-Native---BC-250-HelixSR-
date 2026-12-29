// The figures themselves, so that a change of one is seen (picture_generator_tests holds them against real allocations).
#include "graphics/picture/framegen/fidelityFxBytes.h"
#include "graphics/picture/framegen/fsr3/memoryNeed.h"
#include "graphics/picture/framegen/guideLayout.h"
#include "graphics/picture/framegen/mako/memoryNeed.h"
#include "graphics/picture/framegen/native/memoryNeed.h"
#include "graphics/picture/framegen/memoryNeed.h"
#include "picture/check.h"

using namespace Picture;

namespace {
constexpr Size kGuides {1280, 720};

int MiB(uint64_t bytes) {
	return static_cast<int>(bytes >> 20u);
}
} // namespace

// What RADV asks for on this GPU, read from Mesa 26.3.2 with a made-up kernel driver, in blocks of 64 KiB.
PICTURE_TEST(ImageMemory) {
	using FrameGen::ImageBytes;
	constexpr uint64_t kBlock = 0x10000;
	CHECK(ImageBytes({3840, 2160}, 4) == 510 * kBlock && ImageBytes({3840, 2160}, 4, true) == 703 * kBlock);
	CHECK(ImageBytes({3840, 2160}, 1) == 135 * kBlock && ImageBytes({3840, 2160}, 2) == 255 * kBlock && ImageBytes({3840, 2160}, 8) == 1020 * kBlock);
	CHECK(ImageBytes({3840, 2160}, 1, true) == 193 * kBlock);
	CHECK(ImageBytes({1, 1}, 4) == kBlock && ImageBytes({129, 129}, 4) == 4 * kBlock); // (more than RADV: it has smaller blocks for these)
}

PICTURE_TEST(GeneratorMemory) {
	using FrameGen::Fsr3::BytesFor;
	const FrameGen::Fsr3::Settings usual;
	CHECK(MiB(BytesFor(usual, {3840, 2160}, kGuides, true, false)) == 203 && MiB(BytesFor(usual, {3840, 2160}, kGuides, false, false)) == 140);
	CHECK(MiB(BytesFor(usual, {3840, 2160}, kGuides, true, true)) == 200); // the dynamic cadence: a picture for optical flow, no motion check
	CHECK(MiB(BytesFor(usual, {2560, 1440}, kGuides, true, false)) == 131 && MiB(BytesFor(usual, {1920, 1080}, kGuides, true, false)) == 106);

	const FrameGen::Mako::RuntimeSettings mako;
	CHECK(MiB(RuntimeBytesFor(mako, {3840, 2160}, kGuides, true)) == 178 && MiB(RuntimeBytesFor(mako, {3840, 2160}, kGuides, false)) == 146);
	CHECK(MiB(RuntimeBytesFor(mako, {2560, 1440}, kGuides, true)) == 113);
	CHECK(MiB(FrameGen::Mako::ProgramBytesFor({3840, 2160})) == 435);
}

// What the stage asks for: the generator, and the frames that wait for it.
PICTURE_TEST(GeneratorMemoryOfAStart) {
	using namespace FrameGen;
	const auto ask = [](Choice choice, bool hud, bool program = false) {
		return GeneratorAsk {.choice = choice, .program = program, .output = {3840, 2160}, .guides = kGuides, .without_hud = hud, .fsr3 = {}, .mako = {}};
	};
	const uint64_t frame = ImageBytes({3840, 2160}, 4);
	CHECK(GeneratorBytes(ask({}, true)) == 0);
	CHECK(GeneratorBytes(ask({Maker::Fsr3}, true)) == frame + Fsr3::BytesFor({}, {3840, 2160}, kGuides, true, false));
	CHECK(GeneratorBytes(ask({Maker::Fsr3, true}, false)) == 2 * frame + Fsr3::BytesFor({}, {3840, 2160}, kGuides, false, true));
	CHECK(GeneratorBytes(ask({Maker::Mako}, false, true)) == frame + Mako::ProgramBytesFor({3840, 2160}));
	CHECK(GeneratorBytes(ask({Maker::NativeMotion}, true)) == frame + NativeMotion::BytesFor({3840, 2160}, kGuides));
	CHECK(GeneratorBytes(ask({Maker::NativeMotion}, true)) < GeneratorBytes(ask({Maker::Fsr3}, true))); // (as its description says)
	auto small                = ask({Maker::Fsr3}, true); // with the player's settings, not the usual ones
	small.fsr3.working_height = 1080;
	CHECK(GeneratorBytes(small) == frame + Fsr3::BytesFor(small.fsr3, {3840, 2160}, kGuides, true, false) && GeneratorBytes(small) != GeneratorBytes(ask({Maker::Fsr3}, true)));
	auto kfd_small                = small;
	kfd_small.kfd                 = true;
	kfd_small.fsr3.working_height = 720;
	CHECK(GeneratorBytes(kfd_small) == frame + Fsr3::KfdBytesFor(kfd_small.fsr3, {3840, 2160}, kGuides) &&
	      GeneratorBytes(kfd_small) < GeneratorBytes(ask({Maker::Fsr3}, true)));
	auto title              = ask({Maker::Mako}, true);
	title.mako.optical_flow = false;
	CHECK(GeneratorBytes(title) == frame + Mako::RuntimeBytesFor(title.mako, {3840, 2160}, kGuides, true));

	// With the guide buffer, against the board (gap G35, 4K): FSR 3 took 470 to 580 MiB in all, MAKO FG in Kyty's runtime 270 without pictures
	// without HUD and 490 with them.
	const auto all = [&](Choice choice, bool hud) {
		const Size pictures = hud ? Size {3840, 2160} : Size {};
		return MiB(GeneratorBytes(ask(choice, hud)) + LayOutGuides({.render = {3840, 2160}, .lines = 720, .sets = 6, .planes = 4, .without_hud = pictures}).total);
	};
	CHECK(all({Maker::Fsr3}, true) >= 470 && all({Maker::Fsr3}, true) <= 580);
	CHECK(all({Maker::Mako}, false) >= 260 && all({Maker::Mako}, false) <= 280);
	CHECK(all({Maker::Mako}, true) >= 480 && all({Maker::Mako}, true) <= 500);
}
