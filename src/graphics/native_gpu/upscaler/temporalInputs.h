#pragma once

#include "graphics/shader/shaderBindings.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace NativeUpscaler::Temporal {

// FidelityFX 2.4 creation flags. The six-image helper also translates HDR,
// depth inversion and automatic exposure to NGX feature flags.
constexpr uint32_t kHdr = 1, kInverted = 8, kInfinite = 16, kAutoExposure = 32, kDynamic = 64, kPerceptual = 256;
inline uint32_t DisplayFlags(uint32_t flags, bool fsr, bool srgb) {
	return (flags & ~(kHdr | kAutoExposure | kPerceptual)) | (fsr && srgb ? kPerceptual : 0u);
}

inline bool ValidOffsets(float x, float y, float mx, float my) {
	return std::isfinite(x) && std::isfinite(y) && std::fabs(x) <= 0.5f && std::fabs(y) <= 0.5f &&
	       std::isfinite(mx) && std::isfinite(my) && mx != 0 && my != 0;
}

using Texture = Libs::Graphics::ShaderTextureResource;
inline bool SingleView(const Texture& t, uint32_t w, uint32_t h) {
	return !t.IsNull() && t.Type() == Libs::Graphics::Prospero::ImageType::kColor2D && !t.BaseLevel() && !t.LastLevel() &&
	       !t.BaseArray5() && !t.Depth() && t.Width5() + 1u >= w && t.Height5() + 1u >= h;
}

inline bool GtaViews(const Texture& c, const Texture& d, const Texture& m, const Texture& o, uint32_t w, uint32_t h) {
	if (w < 32 || h < 18 || w > 2560 || h > 1440) return false;
	const Texture* views[] = {&c, &d, &m, &o};
	constexpr uint32_t formats[] = {71, 22, 29, 71};
	for (unsigned i = 0; i < 4; ++i) {
		const auto& t = *views[i];
		if (!SingleView(t, w, h) || t.Width5() + 1u != w || t.Height5() + 1u != h ||
		    static_cast<uint32_t>(t.Format()) != formats[i]) return false;
		for (unsigned j = 0; j < i; ++j) if (t.Base40() == views[j]->Base40()) return false;
	}
	return d.DstSelX() == 4 && m.DstSelX() == 4 && m.DstSelY() == 5;
}

// Strict contract for GTA VI's per-frame R8 reactive/particle mask ([2, 336]).
// Verified from captured planes: 0 on opaque geometry, (0..0.9] on unvectored moving particles/leaves.
inline bool GtaMaskView(const Texture& mask, const Texture& c, const Texture& d, const Texture& m, const Texture& o,
                        uint32_t w, uint32_t h) {
	if (!SingleView(mask, w, h) || mask.Width5() + 1u != w || mask.Height5() + 1u != h ||
	    static_cast<uint32_t>(mask.Format()) != 1u || mask.DstSelX() != 4) return false;
	const uint64_t base = mask.Base40();
	return base != 0 && base != c.Base40() && base != d.Base40() && base != m.Base40() && base != o.Base40();
}

struct CameraPlanes {
	float near_plane = 0.1f;
	float far_plane  = 1e30f;
	float fov_y      = 1.0f;
	bool  infinite   = true;
};

// Extracts live near/far planes and vertical FOV from a right-handed reversed-Z perspective projection matrix
// stored in column-major order (GTA VI TAA block [2, 656, 0] dwords 16..31):
//   m00 = proj[0] = cot(fovY/2) / aspect, m11 = proj[5] = cot(fovY/2),
//   m22 = proj[10] = near / (far - near) (0 if infinite), m23 = proj[11] = -1,
//   m32 = proj[14] = near * far / (far - near) (= near if infinite).
inline bool ExtractReversedZCamera(const float proj[16], uint32_t w, uint32_t h, CameraPlanes* out) {
	if (proj == nullptr || out == nullptr || w < 32 || h < 18) return false;
	const float m00 = proj[0], m11 = proj[5], m22 = proj[10], m23 = proj[11], m32 = proj[14], m33 = proj[15];
	if (!std::isfinite(m00) || !std::isfinite(m11) || !std::isfinite(m22) || !std::isfinite(m23) || !std::isfinite(m32) ||
	    !std::isfinite(m33))
		return false;
	if (std::fabs(m23 + 1.0f) > 1e-4f || std::fabs(m33) > 1e-4f) return false;
	if (m00 < 0.05f || m00 > 100.0f || m11 < 0.05f || m11 > 100.0f) return false;
	const float aspect = static_cast<float>(w) / static_cast<float>(h);
	if (std::fabs((m11 / m00) - aspect) / aspect > 0.05f) return false;
	if (m32 <= 1e-4f || m22 < -1e-6f || m22 >= 1.0f) return false;
	const float m22_clamped = std::max(0.0f, m22);
	const float near_m      = m32 / (1.0f + m22_clamped);
	const bool  inf         = m22_clamped <= 1e-7f;
	const float far_m       = inf ? 1e30f : (m32 / m22_clamped);
	const float fov_y       = 2.0f * std::atan(1.0f / m11);
	if (!std::isfinite(near_m) || !std::isfinite(far_m) || !std::isfinite(fov_y)) return false;
	if (near_m < 0.01f || near_m > 50.0f || far_m <= near_m * 2.0f || fov_y < 0.05f || fov_y > 3.0f) return false;
	*out = {near_m, far_m, fov_y, inf};
	return true;
}

// Formats measured camera planes into the FidelityFX dispatch convention matching the active creation flags.
inline void ApplyCameraPlanes(const CameraPlanes& cam, uint32_t hlx_flags, float* out_near, float* out_far, float* out_fov) {
	const bool inverted = (hlx_flags & kInverted) != 0;
	const bool infinite = (hlx_flags & kInfinite) != 0;
	if (inverted) {
		*out_near = (infinite || cam.infinite) ? 1e30f : cam.far_plane;
		*out_far  = cam.near_plane;
	} else {
		*out_near = cam.near_plane;
		*out_far  = (infinite || cam.infinite) ? 1e30f : cam.far_plane;
	}
	*out_fov = cam.fov_y;
}

// Track only frames actually handed to the helper. Missing one invocation
// breaks current -> previous reprojection even if the gap is less than 100 ms.
struct History {
	uint64_t source = 0, owner = 0;
	uint32_t width = 0, height = 0;
	double   time = 0;

	// `dynamic`: the upscaler follows a title's changing render size (FSR 4's dynamic-resolution contexts), so that alone
	// keeps the history. Marvel's Wolverine changes it every 7 frames or so.
	bool Reset(const History& next, bool requested, bool dynamic = false) const {
		return requested || !source || next.source != source + 1 || owner != next.owner ||
		       (!dynamic && (width != next.width || height != next.height)) || next.time <= time || next.time - time > 0.1;
	}
	float FrameMs(double now) const {
		const double elapsed = now - time;
		return time > 0 && elapsed > 0.001 && elapsed < 0.1 ? static_cast<float>(elapsed * 1000) : 1000.0f / 60;
	}
};

} // namespace NativeUpscaler::Temporal
