// The native-motion generator over a device that keeps books (fakeVulkan.h).
#include "generators/nativeMotionWorld.h"
#include "graphics/picture/framegen/native/works.h"
#include "picture/check.h"

#include <cstdio>
#include <cstring>
#include <limits>

using GeneratorTests::NativeMotionWorld;
using GeneratorTests::NativeMotion::Numbers;

namespace {
void CheckRules() {
	for (const auto& b: FakeVulkan::Broken()) std::fprintf(stderr, "%s\n", b.c_str());
	CHECK(FakeVulkan::Broken().empty());
}
// The numbers of the pass that made the last picture, which has a group for each 8x8 pixels.
Numbers LastPass(const NativeMotionWorld& w) {
	Numbers    n;
	const auto pushes = FakeVulkan::TakePushes();
	CHECK(pushes.size() == 2 && pushes[0].constants.size() == sizeof(n)); // the cut's vote, then the picture
	if (pushes.size() != 2 || pushes[0].constants.size() != sizeof(n)) return n;
	CHECK(pushes[0].x == 1 && pushes[1].x == (w.size.width + 7) / 8 && pushes[1].y == (w.size.height + 7) / 8);
	std::memcpy(&n, pushes[0].constants.data(), sizeof(n));
	return n;
}
} // namespace

// The first frame fills the history; from the second on each has a picture before it. What was held goes back.
PICTURE_TEST(NativeMotionMakesPictures) {
	{
		NativeMotionWorld w;
		CHECK(!w.Next() && FakeVulkan::TakePushes().empty() && w.told_running == 1);
		w.jitter = -0.5f;
		CHECK(w.Next());
		const auto n = LastPass(w);
		CHECK(n.size[0] == 3840 && n.guide[1] == 720 && n.pitch == 1280 && n.inverted == 1 && n.light == 1.0f && n.linear == 0);
		CHECK(n.jitter[0] == -0.5f && n.old_jitter[0] == 0.25f && n.scale[0] == 1.0f / 1280.0f && n.hud_threshold == 0.5f / 1023.0f);
		const int images = FakeVulkan::Living("Image");
		for (int i = 0; i < 20; i++) CHECK(w.Next());
		CHECK(images == 5 && FakeVulkan::Living("Image") == images && FakeVulkan::Living("ImageView") <= 5 + 2 * 2 && w.Held() <= 2 && !w.off);
	}
	CHECK(FakeVulkan::Living() == 0);
	CheckRules();
}

// Whatever breaks the pair costs one picture, not more.
PICTURE_TEST(NativeMotionBreaksThePair) {
	NativeMotionWorld w;
	const auto        once = [&](auto change) {
		CHECK(w.Next());
		change();
		const bool first = w.Next();
		w.cut            = false;
		return !first && w.Next() && w.Next();
	};
	CHECK(!w.Next());
	CHECK(once([&] { w.Pause(); }));
	CHECK(once([&] { w.Skip(); }));
	CHECK(once([&] { w.cut = true; }));
	CHECK(once([&] { w.guides = {960, 540}; }));
	CHECK(once([&] { w.mv_scale = 2.0f; }));
	CHECK(once([&] { w.hud_free = false; }));
	(void)FakeVulkan::TakePushes();
	CHECK(w.Next() && LastPass(w).hud_threshold == 8.0f);
	CHECK(once([&] { w.hud_free = true; }));
	CHECK(once([&] { w.hudless = {1920, 1080}; })); // (of another size than the frame: the scene is taken with the HUD)
	CHECK(once([&] { w.size = {1920, 1080}; }));
	w.has_guides = false;
	CHECK(!w.Next() && !w.Next());
	w.has_guides = true;
	CHECK(!w.Next() && w.Next() && !w.off);
	CheckRules();
}

// Frames it can make nothing from are told and shown alone; it keeps what it has.
PICTURE_TEST(NativeMotionFramesOfNoUse) {
	NativeMotionWorld w;
	CHECK(!w.Next() && w.Next());
	w.pq = true;
	CHECK(!w.Next() && !w.Next() && w.told_unusable == 2);
	w.pq     = false;
	w.format = vk::Format::eB8G8R8A8Unorm;
	CHECK(!w.Next() && w.told_unusable == 3 && w.why == "it can't use this game's picture format");
	w.format = vk::Format::eA2B10G10R10UnormPack32;
	CHECK(!w.Next() && w.Next());
	for (const float bad: {std::numeric_limits<float>::quiet_NaN(), 40.0f}) {
		w.jitter = bad;
		CHECK(!w.Next() && !w.Next());
		w.jitter = 0.0f;
		CHECK(!w.Next() && w.Next());
	}
	w.motion_at = 8196; // (no place a storage buffer can be bound at)
	CHECK(!w.Next());
	w.motion_at = 8192;
	w.guides    = {0, 0};
	CHECK(!w.Next());
	w.guides = {1280, 720};
	CHECK(!w.Next() && w.Next() && !w.off && w.told_unusable == 3);
	CheckRules();
}

// Whatever fails at the start: either pictures are made all the same, or the player is told that they are not, and nothing is left.
PICTURE_TEST(NativeMotionFailedStart) {
	long calls = 0;
	{
		NativeMotionWorld w;
		CHECK(!w.Next() && w.Next());
		calls = FakeVulkan::Calls();
	}
	CHECK(calls > 20);
	for (long at = 1; at <= calls; at++) {
		{
			NativeMotionWorld w(at);
			(void)w.Next();
			(void)w.Next();
			const bool pictures = w.Next();
			CHECK(pictures != w.off);
			CHECK(pictures || (!w.why.empty() && FakeVulkan::Living() == 0)); // (and holds nothing while it is kept)
		}
		if (FakeVulkan::Living() != 0) std::fprintf(stderr, "failing call %ld of %ld leaves %s\n", at, calls, FakeVulkan::Inventory().c_str());
		CHECK(FakeVulkan::Living() == 0);
		CheckRules();
	}
}
