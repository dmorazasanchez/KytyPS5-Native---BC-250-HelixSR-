#pragma once
// Live render resolution on the base-console PSSR titles (Ghost of Yotei, Marvel's Wolverine). Header-only and free of
// Kyty dependencies: tests/NativeGpuPssrBridgeTests.cpp.
#include <array>
#include <cstddef>
#include <cstdint>

namespace NativeUpscaler::BaseLive {

inline constexpr std::array<uint32_t, 3> kHeights {1080, 1296, 1440}; // as GTA VI's PSSR route
inline constexpr uint32_t kWolverineLowest = 1152; // Marvel's Wolverine's smallest step in Fidelity, instead of 1080
// A height on the 128x72 grid as a render level (LevelSize), -1: not on it.
constexpr int LevelOf(uint32_t h) { return h <= 2160 && h >= 432 && (2160 - h) % 72 == 0 ? static_cast<int>((2160 - h) / 72) : -1; }
// The next height of the menu row from `now`; `launch`: a larger size the game was started at stays a choice.
constexpr uint32_t Next(uint32_t now, uint32_t launch, int step, uint32_t lowest = kHeights[0]) {
	std::array<uint32_t, 4> list {lowest, kHeights[1], kHeights[2], launch};
	const int               n = launch > kHeights[2] ? 4 : 3;
	int                     at = 0;
	for (int i = 0; i < n; i++) {
		if (list[static_cast<size_t>(i)] <= now) at = i;
	}
	return list[static_cast<size_t>((at + (step < 0 ? n - 1 : 1)) % n)];
}

// Marvel's Wolverine's Performance mode upscales to 1440 lines instead of 2160: the same ratio there.
constexpr uint32_t Performance(uint32_t h) { return h * 2 / 3; }

} // namespace NativeUpscaler::BaseLive
