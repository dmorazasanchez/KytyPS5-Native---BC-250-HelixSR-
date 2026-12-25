// What the generators say they will take, against what they and FidelityFX then ask a made-up device for: that every image and buffer is counted.
// How large an image is on the board, both sides take from the same rule; ImageMemory in tests/picture holds it against the driver.
#include "generators/fsr3World.h"
#include "generators/makoWorld.h"
#include "generators/nativeMotionWorld.h"
#include "graphics/picture/framegen/fidelityFxBytes.h"
#include "graphics/picture/framegen/fsr3/memoryNeed.h"
#include "graphics/picture/framegen/mako/memoryNeed.h"
#include "graphics/picture/framegen/native/memoryNeed.h"
#include "picture/check.h"

#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <cstdio>

using GeneratorTests::Fsr3World;
using GeneratorTests::MakoWorld;
using Picture::Size;

namespace {
// Never less than it takes, and at most 1 MiB more.
void Compare(const char* what, uint64_t said, uint64_t took) {
	const bool right = said >= took && said - took < (1u << 20u);
	if (!right) std::fprintf(stderr, "%s: said %.2f MiB, took %.2f\n", what, static_cast<double>(said) / 1048576, static_cast<double>(took) / 1048576);
	CHECK(right);
}
uint64_t Bookkeeping(size_t contexts) {
	return ffxGetScratchMemorySizeVK(nullptr, contexts); // (in the process, not of the device)
}
} // namespace

PICTURE_TEST(BackendTakesWhatItSays) {
	for (uint32_t n = 1; n <= 3; n++) Compare("backend", Picture::FrameGen::BackendBytes(n), Bookkeeping(n) + n * 4096ull * 50 * 4);
}

PICTURE_TEST(Fsr3TakesWhatItSays) {
	const auto run = [](const Picture::FrameGen::Fsr3::Settings& settings, vk::Extent2D size, vk::Extent2D guides, bool hudless, bool dynamic) {
		Fsr3World w(settings);
		w.size = w.hudless = size;
		w.output_h         = size.height;
		w.guides           = guides;
		w.title_hudless = w.hud_free = hudless;
		for (int i = 0; i < 3; i++) (void)(dynamic ? w.Dynamic() : w.Fixed());
		CHECK(!w.off);
		Compare("FSR 3", BytesFor(settings, {size.width, size.height}, {1280, 720}, hudless, dynamic), FakeVulkan::Bytes() + Bookkeeping(3));
	};
	Picture::FrameGen::Fsr3::Settings copies, plain, small;
	copies.flow_from_frame      = false;
	copies.flow_divisor         = 4;
	copies.motion_check_dynamic = true;
	plain.motion_check          = false;
	small.working_height        = 1080;
	for (const bool dynamic: {false, true}) {
		for (const bool hudless: {false, true}) {
			for (const auto& settings: {Picture::FrameGen::Fsr3::Settings {}, copies, plain, small}) {
				run(settings, {3840, 2160}, {1280, 720}, hudless, dynamic);
				run(settings, {1920, 1080}, {960, 540}, hudless, dynamic);
			}
			run({}, {3439, 1441}, {1280, 720}, hudless, dynamic);
		}
	}
}

PICTURE_TEST(NativeMotionTakesWhatItSays) {
	for (const auto size: {vk::Extent2D {3840, 2160}, vk::Extent2D {2560, 1440}, vk::Extent2D {1920, 1080}, vk::Extent2D {3439, 1441}}) {
		GeneratorTests::NativeMotionWorld w;
		w.size = w.hudless = size;
		for (int i = 0; i < 3; i++) (void)w.Next();
		CHECK(!w.off);
		Compare("native motion", Picture::FrameGen::NativeMotion::BytesFor({size.width, size.height}, {1280, 720}), FakeVulkan::Bytes());
	}
}

PICTURE_TEST(MakoTakesWhatItSays) {
	Picture::FrameGen::Mako::RuntimeSettings title, no_hud;
	title.optical_flow = false;
	no_hud.hud.on      = false;
	for (const auto& settings: {Picture::FrameGen::Mako::RuntimeSettings {}, title, no_hud}) {
		for (const bool hudless: {false, true}) {
			for (const auto size: {vk::Extent2D {3840, 2160}, vk::Extent2D {1920, 1080}, vk::Extent2D {3439, 1441}}) {
				MakoWorld w(settings, hudless);
				w.size = size;
				for (int i = 0; i < 3; i++) (void)w.Fixed();
				CHECK(!w.Get().Failed());
				Compare("MAKO FG", RuntimeBytesFor(settings, {size.width, size.height}, {1280, 720}, hudless),
				        FakeVulkan::Bytes() + (settings.optical_flow ? Bookkeeping(1) : 0));
			}
		}
	}
}
