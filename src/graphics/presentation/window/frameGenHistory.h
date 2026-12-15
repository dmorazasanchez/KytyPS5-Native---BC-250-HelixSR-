#pragma once

#include "graphics/native_gpu/nativeUpscaler.h"
#include <cmath>

namespace Libs::Graphics::FrameGen::History {

// Four bytes per guide element. Validate the last accessed byte before
// recording either an image copy or a storage-buffer descriptor.
inline uint64_t Bytes(const NativeUpscaler::FgPlane& p) {
	return ((uint64_t(p.height) - 1) * p.pitch + p.width) * 4;
}
inline bool Fits(const NativeUpscaler::FgPlane& p, uint64_t size) {
	return p.width && p.height && p.width <= p.pitch && p.pitch <= 65536 && p.height <= 16384 &&
	       p.offset % 4 == 0 && p.offset <= size && Bytes(p) <= size - p.offset;
}

// Never interpolate with malformed temporal metadata. Reverse/infinite depth
// can legitimately use unusual near/far values, so leave camera policy alone.
inline bool Valid(const NativeUpscaler::FgFrame& f) {
	return std::isfinite(f.frame_ms) && f.frame_ms > 0.0f &&
	       std::isfinite(f.fov_y) && f.fov_y > 0.0f &&
	       std::isfinite(f.jitter[0]) && std::isfinite(f.jitter[1]) &&
	       std::isfinite(f.mv_scale[0]) && std::isfinite(f.mv_scale[1]);
}

// A history may not cross a scene reset, missed boundary, guide allocation change,
// resolution change, or a switch between UI-free and composited color. The next valid frame
// primes the temporal effects instead of displaying a bad interpolation.
inline bool Continuous(const NativeUpscaler::FgFrame& a, const NativeUpscaler::FgFrame& b) {
	return a.seq != 0 && b.seq > a.seq && b.seq - a.seq == 1 && !b.reset &&
	       a.buffer_generation == b.buffer_generation &&
	       a.depth.width == b.depth.width && a.depth.height == b.depth.height &&
	       a.render_w == b.render_w && a.render_h == b.render_h &&
	       a.output_w == b.output_w && a.output_h == b.output_h &&
	       a.hudless_ok == b.hudless_ok &&
	       Valid(a) && Valid(b);
}

} // namespace Libs::Graphics::FrameGen::History
