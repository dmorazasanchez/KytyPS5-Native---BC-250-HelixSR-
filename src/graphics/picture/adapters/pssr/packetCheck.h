// What a game's PSSR packet asks for, and which of Kyty's two ways can serve it.
//
// PSSR is the console's own upscaler. libPsml.cpp writes each call as one packet into the game's commands (guest_gpu/pssr.h: the Request,
// and the Extension with what else the game gave). The GPU skips that packet, so without work of ours the output image is never written and
// the game goes on with whatever it held. Two ways can write it:
//   plain scaling   needs a colour image that can be sampled and an output that can be written;
//   an upscaler     needs depth and motion too, and a packet whose every number is one whose meaning is known (UpscalerContract).
// Everything here is a pure function of the packet. A packet that is refused says why in bits; their numbers are in the log lines.
//
// The contract, the base console's images, the match of the projection and the exposure curve are dmorazasanchez's (KytyPS5-Native-beta).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "graphics/guest_gpu/pssr.h"
#include "graphics/picture/adapters/temporalChecks.h"
#include "graphics/picture/base/base.h"
#include "graphics/picture/gpu/image.h"
#include "graphics/picture/upscale/convention.h"

namespace Picture::Adapters::Pssr {

using Libs::Graphics::Pssr::Extension;
using Libs::Graphics::Pssr::Request;
namespace Packet   = Libs::Graphics::Pssr;
namespace Prospero = Libs::Graphics::Prospero;
using Gpu::Texture;

// What Kyty does at a packet.
enum class Mode : int {
	Off,    // nothing; the first packet is reported
	Probe,  // a log line for each kind of packet
	Linear, // that, and plain scaling
	HlxHdr, // the chosen upscaler, and plain scaling for a packet it does not take
};
inline const char* ModeName(Mode m) { // in the log, and as the switch for it is written
	switch (m) {
		case Mode::Off: return "off";
		case Mode::Probe: return "probe";
		case Mode::Linear: return "linear";
		case Mode::HlxHdr: return "hlx-hdr";
	}
	return "?";
}

// PSSR on the base console: an executable that the loader has let in (loader/pssrUnlock.h). Without one, the Pro console's.
struct BaseSession {
	bool on              = false;
	bool auto_exposure   = false; // its exposure is not one an upscaler can be told of: that meters by itself
	bool own_render_size = false; // the game changes its render size from frame to frame, inside images that stay as they are
	Size output;                  // of the game's PSSR context
	bool (*render_size_ok)(uint32_t w, uint32_t h) = nullptr;
};

// Why plain scaling cannot serve a packet.
enum Linear : uint32_t {
	kShortPacket      = 1u << 0,  // it holds no Request
	kComputeRing      = 1u << 1,  // only the graphics ring, where libPsml's packets are, is handled
	kInCondExec       = 1u << 2,  // inside a conditional range: work put in there would not be skipped with it
	kNoBarrier        = 1u << 3,  // the translator has no fence here, so no cache can be flushed
	kOutputNot2D      = 1u << 4,  // none, or more than one level or layer
	kOutputFormat     = 1u << 5,  // not libPsml's 11_11_10 float
	kOutputTiling     = 1u << 6,  // not libPsml's standard 256B
	kOutputCompressed = 1u << 7,  // DCC: a shader's writes do not keep it right
	kOutputSwizzle    = 1u << 8,  // red, green and blue not stored in order
	kColorNot2D       = 1u << 9,  // none, or a level other than 0 (the program scales by level 0's size)
	kColorFormat      = 1u << 10,
	kRenderRect       = 1u << 11, // empty, larger than the image, or not at its top left
	kAliasing         = 1u << 12, // colour and output begin at the same address
	kRenderTooLarge   = 1u << 13, // Limits
	kOutputTooLarge   = 1u << 14,
};
// Why no upscaler can, besides. UpscalerContract asks for more.
enum TemporalRefusal : uint32_t {
	kSpatialOnly    = 1u << 0, // the library says that the inputs fit no upscaler
	kNoDepth        = 1u << 1,
	kNoMotion       = 1u << 2,
	kDepthUnusable  = 1u << 3, // not 2D, or smaller than the frame
	kMotionUnusable = 1u << 4,
	kMotionFormat   = 1u << 5, // not two floats
	kDepthFormat    = 1u << 6, // neither 32-bit float nor 16-bit unorm
	kNoExtension    = 1u << 7, // what else the game gave is not known
	kOptionalUnused = 1u << 8, // it gave a previous depth or a particle mask, which nothing here can pass on
	kOutputNot4K    = 1u << 9,
};

struct Limits {
	Size render = {2560, 1440}; // the largest a packet of the Pro console's PSSR was seen with
	Size output = {3840, 2160};
};

struct Verdict {
	uint32_t linear   = 0; // Linear bits
	uint32_t temporal = 0; // TemporalRefusal bits
	[[nodiscard]] bool LinearReady() const { return linear == 0; }
	[[nodiscard]] bool TemporalReady() const { return linear == 0 && temporal == 0; }
};

inline Texture Tex(const uint32_t (&words)[8]) {
	Texture t;
	std::memcpy(t.fields, words, sizeof(t.fields));
	return t;
}
inline bool Is2D(const Texture& t) {
	return !t.IsNull() && (t.Type() == Prospero::ImageType::kColor2D || t.Type() == Prospero::ImageType::kColor2DArray);
}
inline Size LevelSize(const Texture& t) { // of the level that the view selects
	return {std::max(1u, (t.Width5() + 1u) >> t.BaseLevel()), std::max(1u, (t.Height5() + 1u) >> t.BaseLevel())};
}
// (4 to 6: X, Y, Z; what W reads is free)
inline bool RgbInOrder(const Texture& t) {
	return t.DstSelX() == 4 && t.DstSelY() == 5 && t.DstSelZ() == 6;
}

// The images of a game that takes the Pro console's way on the base console: its own render targets, the output 16-bit float instead of
// libPsml's 11_11_10. Only a session of the loader's opens this.
inline bool BaseConsoleViews(const Request& r, const Extension& e, const BaseSession& session) {
	if (!session.on || e.source != static_cast<uint32_t>(Packet::Source::Mfsr2) || e.dispatch_id == 0 || e.context_generation == 0 ||
	    Size {e.context_width, e.context_height} != session.output || e.title_flags != Packet::kReverseDepth || e.color_space != 0 || e.encoding != 0 ||
	    r.x != 0 || r.y != 0 || session.render_size_ok == nullptr || !session.render_size_ok(r.width, r.height)) {
		return false;
	}
	const Texture color = Tex(r.input), depth = Tex(r.depth), motion = Tex(r.motion), out = Tex(r.output), exposure = Tex(r.exposure);
	const Size    render {r.width, r.height}, full {3840, 2160};
	const struct {
		const Texture& image;
		uint32_t       format;
		Size           size;
		bool           may_be_larger; // the frame then fills its top left
	} views[] = {{color, 71, render, session.own_render_size},
	             {depth, 22, render, session.own_render_size},
	             {motion, 29, render, session.own_render_size},
	             {out, 71, full, false},
	             {exposure, 77, {1, 1}, false}};
	for (const auto& v: views) {
		const Size has {v.image.Width5() + 1u, v.image.Height5() + 1u};
		if (!SingleView(v.image, v.size.w, v.size.h) || static_cast<uint32_t>(v.image.Format()) != v.format) return false;
		if (has != v.size && !(v.may_be_larger && has.w <= full.w && has.h <= full.h)) return false;
		for (const auto* other = views; other != &v; ++other) {
			if (v.image.Base40() == other->image.Base40()) return false;
		}
	}
	constexpr uint32_t kXyzw = 0xfac; // DST_SEL: every channel as it is stored
	return out.TileMode() == Prospero::TileMode::kRenderTarget && !out.MetaCompress() && !out.WriteCompress() && out.DstSelXYZW() == kXyzw &&
	       color.TileMode() == Prospero::TileMode::kRenderTarget && RgbInOrder(color) && depth.TileMode() == Prospero::TileMode::kDepth &&
	       depth.DstSelX() == 4 && motion.TileMode() == Prospero::TileMode::kRenderTarget && motion.DstSelX() == 4 && motion.DstSelY() == 5 &&
	       !exposure.MetaCompress() && exposure.TileMode() == Prospero::TileMode::kStandard256B && exposure.DstSelXYZW() == kXyzw;
}

// Where the packet stands in the game's commands.
struct Place {
	bool compute_ring = false, cond_exec = false;
	bool barrier = true; // the translator can flush and wait here
};

inline uint32_t AssessLinear(const Request& r, const Extension* ext, const Place& place, const Limits& limits, const BaseSession& session) {
	uint32_t      refused = 0;
	const auto    refuse  = [&refused](bool when, uint32_t bit) { refused |= when ? bit : 0u; };
	const Texture out = Tex(r.output), color = Tex(r.input);
	refuse(place.compute_ring, kComputeRing);
	refuse(place.cond_exec, kInCondExec);
	refuse(!place.barrier, kNoBarrier);
	refuse(!Is2D(out) || out.BaseLevel() != 0 || out.LastLevel() != 0 || out.BaseArray5() != 0 || out.Depth() != 0, kOutputNot2D);
	// The base console's games bring output images of their own. The program writes through the image's own descriptor, so any colour format
	// will do; to refuse one would leave the game's HUD over a black scene.
	const bool format_ok = session.on ? Packet::IsColorFormat(out.Format()) || (ext != nullptr && BaseConsoleViews(r, *ext, session))
	                                  : out.Format() == Prospero::BufferFormat::k11_11_10Float;
	refuse(!format_ok, kOutputFormat);
	refuse(!session.on && out.TileMode() != Prospero::TileMode::kStandard256B, kOutputTiling);
	// (Yotei's: with WRITE_COMPRESS_ENABLE the GPU keeps DCC right for a shader's writes too)
	refuse(out.MetaCompress() && !(session.own_render_size && out.WriteCompress()), kOutputCompressed);
	refuse(!RgbInOrder(out), kOutputSwizzle);
	refuse(!Is2D(color) || color.BaseLevel() != 0, kColorNot2D);
	refuse(!Packet::IsColorFormat(color.Format()), kColorFormat);
	const Size level = LevelSize(color);
	refuse(r.width == 0 || r.height == 0 || r.x != 0 || r.y != 0 || (Is2D(color) && (r.width > level.w || r.height > level.h)), kRenderRect);
	refuse(!color.IsNull() && color.Base40() == out.Base40(), kAliasing);
	refuse(r.width > limits.render.w || r.height > limits.render.h, kRenderTooLarge);
	refuse(out.Width5() + 1u > limits.output.w || out.Height5() + 1u > limits.output.h, kOutputTooLarge);
	return refused;
}
inline uint32_t AssessTemporal(const Request& r, const Extension* ext) {
	uint32_t      refused = 0;
	const auto    refuse  = [&refused](bool when, uint32_t bit) { refused |= when ? bit : 0u; };
	const Texture out = Tex(r.output), depth = Tex(r.depth), motion = Tex(r.motion);
	const auto    holds = [&r](const Texture& t) {
		const Size level = LevelSize(t);
		return Is2D(t) && r.x <= level.w && r.width <= level.w - r.x && r.y <= level.h && r.height <= level.h - r.y;
	};
	const auto flagged = [ext](uint32_t issue) { return ext != nullptr && (ext->issues & issue) != 0; };
	refuse((r.flags & Packet::kSpatialOnly) != 0, kSpatialOnly);
	if (depth.IsNull()) {
		refuse(true, kNoDepth);
	} else {
		refuse(!holds(depth) || flagged(Packet::kDepthInvalid), kDepthUnusable);
		refuse(depth.Format() != Prospero::BufferFormat::k32Float && depth.Format() != Prospero::BufferFormat::k16UNorm, kDepthFormat);
	}
	if (motion.IsNull()) {
		refuse(true, kNoMotion);
	} else {
		refuse(!holds(motion) || flagged(Packet::kMotionInvalid), kMotionUnusable);
		refuse(motion.Format() != Prospero::BufferFormat::k16_16Float && motion.Format() != Prospero::BufferFormat::k32_32Float, kMotionFormat);
	}
	refuse(ext == nullptr, kNoExtension);
	refuse(ext != nullptr && (ext->present & (Packet::kHasPreviousDepth | Packet::kHasParticleMask)) != 0, kOptionalUnused);
	refuse(out.Width5() + 1u != 3840u || out.Height5() + 1u != 2160u, kOutputNot4K);
	return refused;
}
// `r`: null when the packet holds no Request; `ext`: null when it has none.
inline Verdict Assess(const Request* r, const Extension* ext, const Place& place, const Limits& limits = {}, const BaseSession& session = {}) {
	if (r == nullptr) return {kShortPacket, 0};
	return {AssessLinear(*r, ext, place, limits, session), AssessTemporal(*r, ext)};
}

// A depth range whose far end is infinite, as Unreal Engine's reversed depth has it: the library calls it not finite, an upscaler has a
// flag for it (Upscale::kInfinite).
inline bool InfiniteFar(const Extension& e) {
	return (e.present & Packet::kHasDepthRange) != 0 && std::isfinite(e.depth_range[0]) && e.depth_range[0] > 0.0f && std::isinf(e.depth_range[1]) &&
	       e.depth_range[1] > 0.0f;
}

// Whether the packet can go to an upscaler. An upscaler believes what it is told, so everything the packet says must be known to mean what
// the upscaler takes it for: linear HDR colour, reversed depth, jitter and motion in render pixels. A field whose meaning is not known must
// be at rest.
inline bool UpscalerContract(const Request& r, const Extension& e, const Verdict& v) {
	const uint32_t harmless = InfiniteFar(e) ? static_cast<uint32_t>(Packet::kNonFiniteDepthRange) : 0u;
	if (!v.TemporalReady() || r.context == 0 || e.source != static_cast<uint32_t>(Packet::Source::Mfsr2) || e.context_width != 3840 ||
	    e.context_height != 2160 || r.width < 32 || r.height < 18 || (e.issues & ~harmless) != 0) {
		return false;
	}
	if ((r.flags & Packet::kReverseDepth) == 0 || (r.flags & ~(Packet::kReverseDepth | Packet::kAutoExposure | Packet::kReset)) != 0 ||
	    e.title_flags != (r.flags & (Packet::kReverseDepth | Packet::kAutoExposure)) ||
	    (e.present & ~(Packet::kHasColorSpace | Packet::kHasDepthRange)) != 0) {
		return false;
	}
	if (e.encoding != 0 || e.motion_offset[0] != 0 || e.motion_offset[1] != 0 || e.particle_bits != 0 || e.motion_gamma != 0 || e.sharpness != 0 ||
	    !Tex(e.particle_mask).IsNull() || !Tex(e.previous_depth).IsNull()) {
		return false;
	}
	if (!(Packet::Finite2(e.depth_range) || InfiniteFar(e)) ||
	    !ValidOffsets(r.jitter[0], r.jitter[1], r.motion_scale[0], r.motion_scale[1]) || !std::isfinite(r.pre_exposure) ||
	    r.pre_exposure <= 0) {
		return false;
	}
	const Texture color = Tex(r.input), depth = Tex(r.depth), motion = Tex(r.motion), out = Tex(r.output);
	if (!SingleView(out, 3840, 2160) || !RgbInOrder(color) || depth.DstSelX() != 4 || motion.DstSelX() != 4 || motion.DstSelY() != 5) {
		return false;
	}
	const Texture* views[] = {&color, &depth, &motion, &out};
	for (unsigned i = 0; i < 4; ++i) {
		if (!SingleView(*views[i], r.width, r.height)) return false;
		for (unsigned j = 0; j < i; ++j) {
			if (views[i]->Base40() == views[j]->Base40()) return false;
		}
	}
	return true;
}

// Whether `projection` (16 floats, column by column) is the camera of the scene in this packet: the same planes and the same jitter.
inline bool MatchProjection(const Request& r, const Extension& e, const float* projection, Upscale::CameraPlanes* camera) {
	return (e.present & Packet::kHasDepthRange) != 0 && (r.flags & Packet::kReverseDepth) != 0 &&
	       ExtractReversedZCamera(projection, r.width, r.height, camera) && !camera->infinite &&
	       std::abs(camera->near_plane - e.depth_range[0]) < camera->near_plane * 1e-4f &&
	       std::abs(camera->far_plane - e.depth_range[1]) < camera->far_plane * 1e-4f &&
	       std::abs(projection[8] * (-0.5f * static_cast<float>(r.width)) - r.jitter[0]) < 0.0001f &&
	       std::abs(projection[9] * (0.5f * static_cast<float>(r.height)) - r.jitter[1]) < 0.0001f;
}

// ---- The way in and out of the upscaler ----

// What the copy of the colour input does besides copying (the mode bits of pssr_pack.s; 0: the plain copy).
constexpr uint32_t kPackCbSil   = 1u; // repairs a game's shadows, drawn in a checkerboard, at the edges of objects
constexpr uint32_t kPackTonemap = 2u; // compresses exposed HDR colours into what a network for display colours wants
inline uint32_t    PackMode(bool shadow_repair, bool compress) {
	return (shadow_repair ? kPackCbSil : 0u) | (compress ? kPackTonemap : 0u);
}

// The flags the upscaler is made with. Compressed colours are display colours: no HDR, and the exposure is in them already.
inline uint32_t UpscalerFlags(const Request& r, bool compressed, bool auto_exposure = false) {
	if (compressed) return Upscale::kDynamic | Upscale::kInverted;
	return Upscale::kDynamic | Upscale::kHdr | Upscale::kInverted | (auto_exposure || (r.flags & Packet::kAutoExposure) != 0 ? Upscale::kAutoExposure : 0u);
}

// An exposure that the compression uses; the programs take 1 for any other.
inline bool ValidExposure(float e) {
	return std::isfinite(e) && e > 1e-6f && e < 1e6f;
}
// The compression as pssr_pack.s computes it, and its inverse of pssr_tm_unpack_a0.s: y = sqrt(u / (1 + u)), u = colour times exposure. The
// programs are checked against these two.
inline float Compress(float colour, float exposure) {
	const float u = std::isfinite(colour) && colour > 0.0f ? colour * (ValidExposure(exposure) ? exposure : 1.0f) : 0.0f;
	return std::sqrt(std::min(0.999f, u / (1.0f + u)));
}
inline float Expand(float y, float exposure) {
	const float clamped = std::isfinite(y) ? std::clamp(y, 0.0f, 0.9985f) : 0.0f;
	const float squared = clamped * clamped;
	return std::clamp(squared / (1.0f - squared) / (ValidExposure(exposure) ? exposure : 1.0f), 0.0f, 65504.0f);
}
// Whether the packet has an exposure image that both programs can read: one float pixel, not compressed, and none of the other images,
// since the output is written while it is read.
inline bool HasExposureImage(const Request& r) {
	const Texture x      = Tex(r.exposure);
	const auto    format = static_cast<uint32_t>(x.Format());
	if (!SingleView(x, 1, 1) || x.Width5() != 0 || x.Height5() != 0 || x.MetaCompress() || x.DstSelX() != 4 ||
	    (format != 22u && format != 64u && format != 77u)) { // one, two or four 32-bit floats
		return false;
	}
	for (const auto* w: {&r.output, &r.input, &r.depth, &r.motion}) {
		if (Tex(*w).Base40() == x.Base40()) return false;
	}
	return true;
}
// Whether the exposure moved so far between two compressed frames that the upscaler's past frames no longer match the new one.
constexpr float kExposureJump = 6.0f;
inline bool     ExposureJump(float before, float now) {
	return ValidExposure(before) && ValidExposure(now) && (now / before > kExposureJump || before / now > kExposureJump);
}

// ---- The log line ----

// Which packets are written down: the first few, then one now and then, and each that is of another kind than the last.
struct LogGate {
	static constexpr uint64_t kFirst = 8, kEvery = 300;
	uint64_t seen = 0, last_kind = ~0ull;
	bool     Take(uint64_t kind) {
		const bool changed = kind != last_kind;
		last_kind          = kind;
		return ++seen <= kFirst || seen % kEvery == 0 || changed;
	}
};
// What would lead a reader to another conclusion: sizes, flags, what is refused.
inline uint64_t Kind(const Request& r, const Extension* ext, const Verdict& v) {
	uint64_t k = (static_cast<uint64_t>(r.width) << 48u) ^ (static_cast<uint64_t>(r.height) << 32u) ^ (static_cast<uint64_t>(v.linear) << 16u) ^ v.temporal ^
	             (static_cast<uint64_t>(r.flags & ~Packet::kReset) << 40u);
	if (ext != nullptr) k ^= (static_cast<uint64_t>(ext->present) << 24u) ^ (static_cast<uint64_t>(ext->issues) << 8u);
	return k;
}

} // namespace Picture::Adapters::Pssr
