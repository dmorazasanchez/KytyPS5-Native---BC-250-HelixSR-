#pragma once
// PSSR (libScePsml / libScePsml_mfsr2) on the BC-250 native GPU path.
//
// libPsml.cpp writes each dispatch as an R_PSSR NOP (pssr.h: the Request, and the Extension in a version 2 packet)
// into the title's command buffer. Kyty's host command processor runs it on the host Vulkan renderer
// (renderPssr.cpp); on the native path the GPU's CP skips a NOP, so without this the PSSR output image is never
// written and the title's next passes read whatever it held. KYTY_NATIVE_PSSR picks what the translator does at the
// packet (nativeUpscaler.cpp, PssrPacket):
//   unset / 0  nothing on the GPU, as before; the first packet is reported (never silently)
//   probe      that, plus a bounded log line per packet kind: every input's descriptor and this file's verdict
//   linear     probe, plus a spatial upscale of the colour into the output on the GPU when the linear checks pass
//              (scale4_a0: the existing 5-tap bicubic, through the title's own T#s, behind full barriers)
//   hlx-hdr    experimental, explicit linear-HDR Request contract, never enables Pro mode.
//              Requires valid temporal inputs, a 4K context and separate HLX selection.
//              Uses the spatial write during startup and on failed or ineligible frames.
//
#include "graphics/native_gpu/upscaler/temporalInputs.h"
// Header-only and pure (no GPU, no guest memory), unit-tested in tests/NativeGpuPssrBridgeTests.cpp.
#include "graphics/guest_gpu/pssr.h"
#include "loader/gtaPssr.h"
#include "graphics/shader/shaderBindings.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace NativeUpscaler::PssrBridge {

namespace Pssr = Libs::Graphics::Pssr;
namespace Gpu  = Libs::Graphics::Prospero;
using Texture  = Libs::Graphics::ShaderTextureResource;

enum class Mode : int { Off = 0, Probe = 1, Linear = 2, HlxHdr = 3 };
inline Mode ParseMode(const char* v) {
	if (v == nullptr) return Mode::Off;
	if (std::strcmp(v, "probe") == 0) return Mode::Probe;
	if (std::strcmp(v, "hlx-hdr") == 0) return Mode::HlxHdr;
	if (std::strcmp(v, "linear") == 0) return Mode::Linear;
	return Mode::Off;
}
inline const char* ModeName(Mode m) {
	switch (m) {
		case Mode::Off: return "off";
		case Mode::Probe: return "probe";
		case Mode::Linear: return "linear";
		case Mode::HlxHdr: return "hlx-hdr";
	}
	return "?";
}

// Why the GPU-side spatial upscale cannot run for a packet (any bit: the packet stays a skipped NOP).
enum Linear : uint32_t {
	kShortPacket       = 1u << 0,  // no Request in the body
	kComputeRing       = 1u << 1,  // only the gfx ring (where libPsml's packets are) is handled
	kInCondExec        = 1u << 2,  // inside a COND_EXEC range: inserted work would not be skipped with it
	kNoBarrier         = 1u << 3,  // the translator has no fence to wait on (no cache flush/invalidate possible)
	kOutputNot2D       = 1u << 4,  // null, not a 2D image, or more than one level/layer
	kOutputFormat      = 1u << 5,  // not 11_11_10 float (libPsml's contract)
	kOutputTiling      = 1u << 6,  // not standard 256B (libPsml's contract)
	kOutputCompressed  = 1u << 7,  // DCC metadata on: a shader store does not keep it coherent
	kOutputSwizzle     = 1u << 8,  // RGB not stored in order (the host path remaps; the store here would not)
	kColorNot2D        = 1u << 9,  // null, not a 2D image, or a selected level other than 0
	kColorFormat       = 1u << 10, // not an IsColorFormat format
	kRenderRect        = 1u << 11, // zero, past the colour image, or not at (0, 0) (scale4 reads the top-left)
	kAliasing          = 1u << 12, // colour and output images start at the same address
	kRenderTooLarge    = 1u << 13, // above Limits::max_render (memory scope: <= 1440p)
	kOutputTooLarge    = 1u << 14, // above Limits::max_output
};
// Common temporal checks. HlxContract narrows these to one explicit profile.
enum TemporalRefusal : uint32_t {
	kSpatialOnly     = 1u << 0,  // the library marked the inputs as fitting no temporal upscaler
	kNoDepth         = 1u << 1,
	kNoMotion        = 1u << 2,
	kDepthUnusable   = 1u << 3,  // Extension: kDepthInvalid (or not 2D / short of the rectangle here)
	kMotionUnusable  = 1u << 4,
	kMotionFormat    = 1u << 5,  // not two-channel 16/32-bit float
	kDepthFormat     = 1u << 6,  // not 32-bit float or 16-bit unorm (HLX's depth region formats)
	kNoExtension     = 1u << 7,  // a version 1 packet: the optional inputs and checks are unknown
	kOptionalUnused  = 1u << 8,  // the title gave a previous depth or particle mask no backend may take yet
	kOutputNot4K     = 1u << 9,  // HLX's layout: 3840x2160 output
};

struct Limits {
	uint32_t max_render_w = 2560, max_render_h = 1440; // GTA VI's render-target pool (gta-live-render-scope)
	uint32_t max_output_w = 3840, max_output_h = 2160;
};

struct Verdict {
	uint32_t linear   = 0; // Linear bits
	uint32_t temporal = 0; // Temporal bits (in addition to linear)
	[[nodiscard]] bool LinearReady() const { return linear == 0; }
	[[nodiscard]] bool TemporalReady() const { return linear == 0 && temporal == 0; }
};

inline Texture Tex(const uint32_t (&words)[8]) {
	Texture t;
	std::memcpy(t.fields, words, sizeof(t.fields));
	return t;
}
inline bool Is2D(const Texture& t) {
	return !t.IsNull() && (t.Type() == Gpu::ImageType::kColor2D || t.Type() == Gpu::ImageType::kColor2DArray);
}
inline uint32_t LevelWidth(const Texture& t) { return std::max(1u, (t.Width5() + 1u) >> t.BaseLevel()); }
inline uint32_t LevelHeight(const Texture& t) { return std::max(1u, (t.Height5() + 1u) >> t.BaseLevel()); }
// X, Y, Z read from components 0, 1, 2 (DST_SEL values 4..7 are X..W); W is free.
inline bool RgbInOrder(const Texture& t) { return t.DstSelX() == 4 && t.DstSelY() == 5 && t.DstSelZ() == 6; }

// Observed PPSA38500 01.002.001 mfsr2 views. RGBA16F render targets use
// their own T# for image_store. Never change a format or tile bit in place.
// Only the loader-approved session can select this second output contract.
inline bool GtaMfsr2(const Pssr::Request& r, const Pssr::Extension& e) {
	if (e.source != uint32_t(Pssr::Source::Mfsr2) || !e.dispatch_id || !e.context_generation ||
	    e.context_width != 3840 || e.context_height != 2160 || e.title_flags != Pssr::kReverseDepth ||
	    e.color_space || e.encoding || r.x || r.y || !Loader::GtaPssr::SupportedSize(r.width, r.height)) return false;
	const auto c = Tex(r.input), d = Tex(r.depth), m = Tex(r.motion), o = Tex(r.output), x = Tex(r.exposure);
	const Texture* views[] = {&c, &d, &m, &o, &x};
	constexpr uint32_t formats[] = {71, 22, 29, 71, 77};
	for (unsigned i = 0; i < 5; ++i) {
		const auto& t = *views[i];
		const uint32_t w = i == 4 ? 1 : i == 3 ? 3840 : r.width;
		const uint32_t h = i == 4 ? 1 : i == 3 ? 2160 : r.height;
		if (!Temporal::SingleView(t, w, h) || t.Width5() + 1 != w || t.Height5() + 1 != h ||
		    uint32_t(t.Format()) != formats[i]) return false;
		for (unsigned j = 0; j < i; ++j) if (t.Base40() == views[j]->Base40()) return false;
	}
	if (o.TileMode() != Gpu::TileMode::kRenderTarget ||
	    o.MetaCompress() || o.WriteCompress() || o.DstSelXYZW() != 0xfac ||
	    c.TileMode() != Gpu::TileMode::kRenderTarget || !RgbInOrder(c) ||
	    d.TileMode() != Gpu::TileMode::kDepth || m.TileMode() != Gpu::TileMode::kRenderTarget ||
	    d.DstSelX() != 4 || m.DstSelX() != 4 || m.DstSelY() != 5 ||
	    x.MetaCompress() || x.TileMode() != Gpu::TileMode::kStandard256B || x.DstSelXYZW() != 0xfac) return false;
	return true;
}

inline bool MatchProjection(const Pssr::Request& r, const Pssr::Extension& e, const float* p,
                            Temporal::CameraPlanes* camera) {
	return (e.present & Pssr::kHasDepthRange) && (r.flags & Pssr::kReverseDepth) &&
	       Temporal::ExtractReversedZCamera(p, r.width, r.height, camera) && !camera->infinite &&
	       std::abs(camera->near_plane - e.depth_range[0]) < camera->near_plane * 1e-4f &&
	       std::abs(camera->far_plane - e.depth_range[1]) < camera->far_plane * 1e-4f &&
	       std::abs(p[8] * (-0.5f * r.width) - r.jitter[0]) < 0.0001f &&
	       std::abs(p[9] * (0.5f * r.height) - r.jitter[1]) < 0.0001f;
}

// Generalized base-mode psml_mfsr2 contract (non-GTA titles: Ghost of Yotei, Marvel's Wolverine).
// Accepts dynamic render rectangles inside larger render targets, optional 1x1 exposure, and either R11G11B10F
// or RGBA16F outputs in Standard256B or RenderTarget tiling (RGB in order; DCC allowed only when
// WRITE_COMPRESS_ENABLE is set so hardware keeps DCC coherent on compute image_store).
inline bool BaseMfsr2(const Pssr::Request& r, const Pssr::Extension& e) {
	if (e.source != uint32_t(Pssr::Source::Mfsr2) || !e.dispatch_id || !e.context_generation ||
	    e.context_width < 960 || e.context_width > 3840 || e.context_height < 540 || e.context_height > 2160 ||
	    e.encoding != 0 || r.x != 0 || r.y != 0 ||
	    r.width < 32 || r.height < 18 || r.width > e.context_width || r.height > e.context_height) {
		return false;
	}
	const auto c = Tex(r.input), d = Tex(r.depth), m = Tex(r.motion), o = Tex(r.output);
	if (!Temporal::SingleView(o, e.context_width, e.context_height) || !Pssr::IsColorFormat(o.Format()) ||
	    (o.MetaCompress() && !o.WriteCompress()) || !RgbInOrder(o) ||
	    (o.TileMode() != Gpu::TileMode::kStandard256B && o.TileMode() != Gpu::TileMode::kRenderTarget)) {
		return false;
	}
	if (!Temporal::SingleView(c, r.width, r.height) || !Pssr::IsColorFormat(c.Format()) || !RgbInOrder(c)) return false;
	if (!Temporal::SingleView(d, r.width, r.height) || d.DstSelX() != 4) return false;
	if (!Temporal::SingleView(m, r.width, r.height) || m.DstSelX() != 4 || m.DstSelY() != 5) return false;
	const Texture* views[] = {&c, &d, &m, &o};
	for (unsigned i = 0; i < 4; ++i) {
		for (unsigned j = 0; j < i; ++j) {
			if (views[i]->Base40() == views[j]->Base40()) return false;
		}
	}
	return true;
}

// A title's output size can change for a moment (Marvel's Wolverine: 2560x1440 on a 3840x2160 context while it loads).
// The running helper is for one size, so it follows a smaller size only once that lasted kFrames dispatches in a row
// (loading screens took 295 and 883), and a larger one at once.
struct OutputSettle {
	static constexpr uint32_t kFrames = 1800;
	uint32_t w = 0, h = 0, n = 0;
	bool Settled(uint32_t ow, uint32_t oh, uint32_t helper_w, uint32_t helper_h) {
		if (ow >= helper_w && oh >= helper_h) {
			n = 0;
			return true;
		}
		n = ow == w && oh == h ? n + 1 : 1;
		w = ow, h = oh;
		if (n < kFrames) return false;
		n = 0;
		return true;
	}
};

inline Verdict Assess(bool parsed, const Pssr::Request& r, const Pssr::Extension* ext, bool compute_ring, bool cond_exec,
                      bool barrier, const Limits& lim = {}, bool base = false, bool gta = true) {
	Verdict v;
	if (!parsed) {
		v.linear = kShortPacket;
		return v;
	}
	if (compute_ring) v.linear |= kComputeRing;
	if (cond_exec) v.linear |= kInCondExec;
	if (!barrier) v.linear |= kNoBarrier;
	const Texture out = Tex(r.output), color = Tex(r.input);
	if (!Is2D(out) || out.BaseLevel() != 0 || out.LastLevel() != 0 || out.BaseArray5() != 0 || out.Depth() != 0) {
		v.linear |= kOutputNot2D;
	}
	const bool captured = base && ext && (gta ? GtaMfsr2(r, *ext) : BaseMfsr2(r, *ext));
	if (base ? !captured : out.Format() != Gpu::BufferFormat::k11_11_10Float) v.linear |= kOutputFormat;
	if (!captured && out.TileMode() != Gpu::TileMode::kStandard256B) v.linear |= kOutputTiling;
	if (out.MetaCompress() && !(captured && out.WriteCompress())) v.linear |= kOutputCompressed;
	if (!RgbInOrder(out)) v.linear |= kOutputSwizzle;
	// (scale4_a0 normalises by the image's level-0 size: a selected mip is refused)
	if (!Is2D(color) || color.BaseLevel() != 0) v.linear |= kColorNot2D;
	if (!Pssr::IsColorFormat(color.Format())) v.linear |= kColorFormat;
	if (r.width == 0 || r.height == 0 || r.x != 0 || r.y != 0 || (Is2D(color) && (r.width > LevelWidth(color) || r.height > LevelHeight(color)))) {
		v.linear |= kRenderRect;
	}
	if (!color.IsNull() && color.Base40() == out.Base40()) v.linear |= kAliasing;
	const uint32_t max_rw = (base && !gta) ? std::max(lim.max_render_w, 3840u) : lim.max_render_w;
	const uint32_t max_rh = (base && !gta) ? std::max(lim.max_render_h, 2160u) : lim.max_render_h;
	if (r.width > max_rw || r.height > max_rh) v.linear |= kRenderTooLarge;
	const uint32_t ow = out.Width5() + 1u, oh = out.Height5() + 1u;
	if (ow > lim.max_output_w || oh > lim.max_output_h) v.linear |= kOutputTooLarge;

	// The temporal view.
	if ((r.flags & Pssr::kSpatialOnly) != 0) v.temporal |= kSpatialOnly;
	const Texture depth = Tex(r.depth), motion = Tex(r.motion);
	if (depth.IsNull()) v.temporal |= kNoDepth;
	if (motion.IsNull()) v.temporal |= kNoMotion;
	const auto holds = [&](const Texture& t) { return Is2D(t) && r.x <= LevelWidth(t) && r.width <= LevelWidth(t) - r.x && r.y <= LevelHeight(t) && r.height <= LevelHeight(t) - r.y; };
	if (!depth.IsNull() && (!holds(depth) || (ext != nullptr && (ext->issues & Pssr::kDepthInvalid) != 0))) v.temporal |= kDepthUnusable;
	if (!motion.IsNull() && (!holds(motion) || (ext != nullptr && (ext->issues & Pssr::kMotionInvalid) != 0))) v.temporal |= kMotionUnusable;
	if (!motion.IsNull() && motion.Format() != Gpu::BufferFormat::k16_16Float && motion.Format() != Gpu::BufferFormat::k32_32Float) {
		v.temporal |= kMotionFormat;
	}
	if (!depth.IsNull() && depth.Format() != Gpu::BufferFormat::k32Float && depth.Format() != Gpu::BufferFormat::k16UNorm) {
		v.temporal |= kDepthFormat;
	}
	if (ext == nullptr) {
		v.temporal |= kNoExtension;
	} else if (gta && (ext->present & (Pssr::kHasPreviousDepth | Pssr::kHasParticleMask)) != 0) {
		v.temporal |= kOptionalUnused;
	}
	if (gta && (ow != 3840u || oh != 2160u)) v.temporal |= kOutputNot4K;
	return v;
}

// hlx-hdr is an explicit opt-in to the Request contract (linear HDR,
// render-pixel jitter and motion to the previous frame). A floating-point
// format or the undocumented color_space byte alone cannot establish that.
// Only the mfsr2 profile with reversed device Z is in scope. Copy through
// each original T# into the helper's fixed RGBA16F/R32F/RG16F formats.
inline bool HlxContract(const Pssr::Request& r, const Pssr::Extension& e, const Verdict& v, bool gta = true) {
	if (!v.TemporalReady() || !r.context || e.source != static_cast<uint32_t>(Pssr::Source::Mfsr2) ||
	    e.issues || r.width < 32 || r.height < 18 ||
	    (r.flags & Pssr::kReverseDepth) == 0 || (r.flags & ~(Pssr::kReverseDepth | Pssr::kAutoExposure | Pssr::kReset)) ||
	    e.encoding || e.motion_offset[0] || e.motion_offset[1] || e.motion_gamma ||
	    !Pssr::Finite2(e.depth_range) ||
	    !Temporal::ValidOffsets(r.jitter[0], r.jitter[1], r.motion_scale[0], r.motion_scale[1]) ||
	    !std::isfinite(r.pre_exposure) || r.pre_exposure <= 0) return false;
	if (gta) {
		if (e.context_width != 3840 || e.context_height != 2160 ||
		    e.title_flags != (r.flags & (Pssr::kReverseDepth | Pssr::kAutoExposure)) ||
		    (e.present & ~(Pssr::kHasColorSpace | Pssr::kHasDepthRange)) ||
		    e.particle_bits || e.sharpness ||
		    !Tex(e.particle_mask).IsNull() || !Tex(e.previous_depth).IsNull()) return false;
	} else {
		if (e.context_width < 960 || e.context_width > 3840 || e.context_height < 540 || e.context_height > 2160) return false;
	}
	const auto c = Tex(r.input), d = Tex(r.depth), m = Tex(r.motion), o = Tex(r.output);
	if (!Temporal::SingleView(o, e.context_width, e.context_height) || !RgbInOrder(c) || d.DstSelX() != 4 ||
	    m.DstSelX() != 4 || m.DstSelY() != 5) return false;
	const Texture* views[] = {&c, &d, &m, &o};
	for (unsigned i = 0; i < 4; ++i) {
		if (!Temporal::SingleView(*views[i], r.width, r.height)) return false;
		for (unsigned j = 0; j < i; ++j) if (views[i]->Base40() == views[j]->Base40()) return false;
	}
	return true;
}

inline uint32_t HlxFlags(const Pssr::Request& r, bool auto_exposure_fallback = false, bool perceptual_bridge = false) {
	// Explicit KHL2 exposure is mutually exclusive with automatic exposure.
	// When the reversible perceptual exposure bridge compresses exposed HDR into [0, 1)
	// before KHL1 DLSS, run DLSS in SDR mode (IsHDR=0, AutoExposure=0) and invert back on unpack.
	if (perceptual_bridge) return Temporal::kDynamic | Temporal::kInverted;
	return Temporal::kDynamic | Temporal::kHdr | Temporal::kInverted |
	       (((r.flags & Pssr::kAutoExposure) || auto_exposure_fallback) ? Temporal::kAutoExposure : 0u);
}

// Exact CPU mirror of pssr_pack.s / pssr_tm_unpack_a0.s reversible perceptual exposure curve.
inline float SafeExposure(float exp) {
	return (std::isfinite(exp) && exp > 1e-6f && exp < 1e6f) ? exp : 1.0f;
}
inline float PerceptualForward(float c, float exp) {
	const float e = SafeExposure(exp);
	const float u = (std::isfinite(c) && c > 0.0f) ? (c * e) : 0.0f;
	const float f = std::min(0.999f, u / (1.0f + u));
	return std::sqrt(f);
}
inline float PerceptualInverse(float y, float exp) {
	const float e  = SafeExposure(exp);
	const float yc = std::isfinite(y) ? std::min(std::max(y, 0.0f), 0.9985f) : 0.0f;
	const float y2 = yc * yc;
	const float u  = y2 / (1.0f - y2);
	return std::min(std::max(u / e, 0.0f), 65504.0f);
}

// The probe's log policy: the first kFirst packets, then one in kEvery, and any packet whose kind changed.
struct LogGate {
	static constexpr uint64_t kFirst = 8, kEvery = 300;
	uint64_t seen = 0, last_kind = ~0ull;
	bool Take(uint64_t kind) {
		const bool changed = kind != last_kind;
		last_kind          = kind;
		return ++seen <= kFirst || seen % kEvery == 0 || changed;
	}
};
// A packet's kind for the gate: what would change a reader's conclusion (sizes, formats, flags, verdict).
inline uint64_t Kind(const Pssr::Request& r, const Pssr::Extension* ext, const Verdict& v) {
	uint64_t k = (static_cast<uint64_t>(r.width) << 48u) ^ (static_cast<uint64_t>(r.height) << 32u) ^ (static_cast<uint64_t>(v.linear) << 16u) ^
	             v.temporal ^ (static_cast<uint64_t>(r.flags & ~Pssr::kReset) << 40u);
	if (ext != nullptr) k ^= (static_cast<uint64_t>(ext->present) << 24u) ^ (static_cast<uint64_t>(ext->issues) << 8u);
	return k;
}

} // namespace NativeUpscaler::PssrBridge
