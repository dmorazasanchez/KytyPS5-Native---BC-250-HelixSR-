// Presenter FramePool selection and idle eviction (graphics/presentation/window/framePoolPolicy.h).
#include "graphics/presentation/window/framePoolPolicy.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

namespace {

namespace Policy = Libs::Graphics::FramePoolPolicy;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "FramePoolPolicyTests: failed: %s\n", message);
		std::abort();
	}
}

struct Slot {
	uint32_t w = 0, h = 0;
	int      format = 0;
	bool     image = true;
	uint64_t present_tick = 0;
	uint64_t last_acquire = 0;
};

bool SameKey(const Slot& a, const Slot& b) {
	return a.image && b.image && a.w == b.w && a.h == b.h && a.format == b.format;
}

// The eviction rule FramePool::Acquire applies to a free slot `idle` after handing out `taken` for (w, h, format).
bool Evicts(const std::vector<Slot>& all, const Slot& idle, const Slot* taken, uint32_t w, uint32_t h, int format,
            uint64_t now) {
	const bool compatible = idle.w == w && idle.h == h && idle.format == format;
	if (!idle.image || !Policy::IdleFor(now, idle.last_acquire) || compatible) {
		return false;
	}
	return !Policy::KeyRecentlyAcquired(
	    all, now, [&](const Slot& o) { return &o != taken && SameKey(o, idle); },
	    [](const Slot& o) { return o.last_acquire; });
}

void TestIdleFor() {
	Check(!Policy::IdleFor(0, 0), "a fresh pool is not idle");
	Check(!Policy::IdleFor(120, 0), "exactly the window is not idle");
	Check(Policy::IdleFor(121, 0), "past the window is idle");
	constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
	Check(!Policy::IdleFor(5, kMax - 10), "wrap: 16 acquisitions across the wrap are recent");
	Check(Policy::IdleFor(200, kMax - 10), "wrap: 211 acquisitions across the wrap are idle");
}

void TestPickOldest() {
	std::vector<Slot> free = {{3840, 2160, 1, true, 30}, {2560, 1440, 1, true, 10}, {3840, 2160, 1, true, 20},
	                          {3840, 2160, 1, true, 40}};
	const auto tick = [](const Slot& s) { return s.present_tick; };
	auto it = Policy::PickOldest(free.begin(), free.end(), [](const Slot& s) { return s.w == 3840; }, tick);
	Check(it != free.end() && it->present_tick == 20, "oldest compatible, not the first compatible");
	it = Policy::PickOldest(free.begin(), free.end(), [](const Slot&) { return true; }, tick);
	Check(it != free.end() && it->w == 2560, "oldest of any size");
	it = Policy::PickOldest(free.begin(), free.end(), [](const Slot& s) { return s.w == 1920; }, tick);
	Check(it == free.end(), "no compatible frame");
	std::vector<Slot> ties = {{1, 1, 1, true, 5}, {1, 1, 1, true, 5}};
	it = Policy::PickOldest(ties.begin(), ties.end(), [](const Slot&) { return true; }, tick);
	Check(it == ties.begin(), "ties keep the first");
	// Ahead acquisition: a busy older slot is skipped for a finished newer one.
	const uint64_t completed = 25;
	it = Policy::PickOldest(
	    free.begin(), free.end(), [&](const Slot& s) { return s.w == 3840 && s.present_tick <= completed; }, tick);
	Check(it != free.end() && it->present_tick == 20, "ahead picks only finished frames");
}

void TestAlternatingSizesKept() {
	// 2x FG: 4K real frames and 1440p generated frames alternate. A 4K free slot idle for > 120 acquisitions stays
	// while another 4K frame was acquired recently.
	const uint64_t    now = 1000;
	std::vector<Slot> all = {
	    {3840, 2160, 1, true, 0, 700},  // idle 4K spare
	    {3840, 2160, 1, true, 0, 999},  // 4K in use
	    {2560, 1440, 1, true, 0, 1000}, // the 1440p frame just handed out
	    {2560, 1440, 1, true, 0, 998},
	};
	Check(!Evicts(all, all[0], &all[2], 2560, 1440, 1, now), "an idle 4K spare survives while 4K is in use");
	// Old behaviour would have freed it: other size, idle > 120.
	Check(Policy::IdleFor(now, all[0].last_acquire), "the spare is idle on its own");
}

void TestAbandonedModeFreed() {
	const uint64_t    now = 1000;
	std::vector<Slot> all = {
	    {1920, 1080, 2, true, 0, 30},   // startup blank frame, swapchain format
	    {1920, 1080, 2, true, 0, 31},
	    {3840, 2160, 1, true, 0, 999},
	    {3840, 2160, 1, true, 0, 1000}, // just handed out
	};
	Check(Evicts(all, all[0], &all[3], 3840, 2160, 1, now), "abandoned startup frames are freed");
	Check(Evicts(all, all[1], &all[3], 3840, 2160, 1, now), "every abandoned frame of the mode is freed");
	Check(!Evicts(all, all[2], &all[3], 3840, 2160, 1, now), "the requested size is never freed");
}

void TestRepurposedFrameDoesNotPinOldKey() {
	// The frame just handed out still carries its old 4K image (Configure gives it 1440p next); it must not count
	// as a recent 4K acquisition.
	const uint64_t    now = 1000;
	std::vector<Slot> all = {
	    {3840, 2160, 1, true, 0, 500},  // idle 4K
	    {3840, 2160, 1, true, 0, 1000}, // repurposed for 1440p this acquisition
	    {2560, 1440, 1, true, 0, 999},
	};
	Check(Evicts(all, all[0], &all[1], 2560, 1440, 1, now), "a repurposed frame does not pin its old size");
	Check(!Evicts(all, all[0], nullptr, 2560, 1440, 1, now), "a real recent 4K acquisition does pin it");
}

void TestImagelessIgnored() {
	const uint64_t    now = 1000;
	std::vector<Slot> all = {
	    {3840, 2160, 1, false, 0, 10}, // already freed
	    {3840, 2160, 1, true, 0, 20},
	    {2560, 1440, 1, true, 0, 1000},
	};
	Check(!Evicts(all, all[0], &all[2], 2560, 1440, 1, now), "an imageless frame is not freed again");
	Check(Evicts(all, all[1], &all[2], 2560, 1440, 1, now), "an imageless frame does not pin its old size");
}

} // namespace

int main() {
	TestIdleFor();
	TestPickOldest();
	TestAlternatingSizesKept();
	TestAbandonedModeFreed();
	TestRepurposedFrameDoesNotPinOldKey();
	TestImagelessIgnored();
	std::printf("FramePoolPolicyTests: ok\n");
	return 0;
}
