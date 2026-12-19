// Presenter FramePool selection and idle-eviction rules (swapchain.cpp FramePool::Acquire), kept free of Vulkan so
// tests/FramePoolPolicyTests.cpp can drive them with plain structs.
#pragma once

#include <cstdint>

namespace Libs::Graphics::FramePoolPolicy {

// A frame unused for this many pool acquisitions (~2 s at 60 flips/s) may give its image back.
inline constexpr uint64_t kIdleAcquisitions = 120;

// `last` is a value the pool's acquisition count `now` had (last <= now); unsigned subtraction keeps it wrap-safe.
[[nodiscard]] constexpr bool IdleFor(uint64_t now, uint64_t last) {
	return now - last > kIdleAcquisitions;
}

// The element of [begin, end) with the smallest present tick that `eligible` accepts (the oldest presentation, so
// the one most likely already finished on the GPU); `end` when none does. Ties keep the first.
template <typename It, typename Eligible, typename Tick>
It PickOldest(It begin, It end, const Eligible& eligible, const Tick& tick) {
	It best = end;
	for (It it = begin; it != end; ++it) {
		if (!eligible(*it)) {
			continue;
		}
		if (best == end || tick(*it) < tick(*best)) {
			best = it;
		}
	}
	return best;
}

// Whether a frame of `all` that `same_key` accepts (the idle frame's extent and format) was handed out within the
// idle window. While a title alternates two sizes (2x frame generation: 4K real frames, 1440p generated ones) each
// size is in use and no idle frame of it is freed; a size nobody asked for in the window (the startup's blank frames,
// a mode the title left) is.
template <typename Range, typename SameKey, typename LastAcquire>
bool KeyRecentlyAcquired(const Range& all, uint64_t now, const SameKey& same_key, const LastAcquire& last_acquire) {
	for (const auto& f: all) {
		if (same_key(f) && !IdleFor(now, last_acquire(f))) {
			return true;
		}
	}
	return false;
}

} // namespace Libs::Graphics::FramePoolPolicy
