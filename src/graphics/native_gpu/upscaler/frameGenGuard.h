#pragma once

#include <cstdint>

namespace NativeUpscaler::FrameGenGuard {
// The live route drains the old allocation before accepting a new preset.
// Reserve exactly the packed plane, using the same integer reduction as FgEmit.
constexpr uint32_t GuideFactor(uint32_t height, uint32_t limit) {
	return height > limit ? (height + limit - 1) / limit : 1;
}
constexpr uint32_t PackedExtent(uint32_t pixels, uint32_t factor) {
	return (pixels + factor - 1) / factor;
}

// Only the full 1:1 TAA capture uses the same samples for both consumers.
// The HLX targets must use the single- and dual-channel copy formats.
constexpr bool CanShareGuides(uint32_t factor, bool linear, uint32_t w, uint32_t h, uint32_t render_w, uint32_t render_h,
                              uint32_t dw, uint32_t dh, uint32_t depth_format, uint32_t mw, uint32_t mh, uint32_t motion_format) {
	return factor == 1 && !linear && w == render_w && h == render_h && w <= dw && h <= dh && w <= mw && h <= mh &&
	       depth_format == 22 && motion_format == 29;
}

enum class Wait { None, Upscaler, Memory, Pressure, Stabilizing };

// Re-evaluate the reason on every check: the helper starting is only one possible
// blocker. Once it runs, a memory wait must replace the startup message.
inline Wait ResumeWait(bool upscaler_starting, long headroom, double stall,
                       long minimum_memory, double maximum_stall, int required_checks, int& healthy_checks) {
	Wait reason = Wait::None;
	if (upscaler_starting) reason = Wait::Upscaler;
	else if (headroom < minimum_memory) reason = Wait::Memory;
	else if (stall >= maximum_stall) reason = Wait::Pressure;
	if (reason != Wait::None) {
		healthy_checks = 0;
		return reason;
	}
	return ++healthy_checks >= required_checks ? Wait::None : Wait::Stabilizing;
}
} // namespace NativeUpscaler::FrameGenGuard
