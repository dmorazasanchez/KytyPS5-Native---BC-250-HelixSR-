#pragma once

// Output-relative live frame generation quality (FSR 3.1 frame interpolation in the presenter) and the estimated
// resources each choice allocates. Pure and constexpr: the translator, the presenter, the PS menu and the unit
// tests use the same dimensions for HUD-less slots, interpolation and the memory guard.
//
// The FG height is a property of the output only. It does not follow the render resolution or the upscaler (DLSS /
// FSR 4): those change the guide planes (render-resolution depth and motion), never the interpolated image.
//   3840 x 2160 output: 2160 (full output, the default) or 1440
//   2560 x 1440 output: 1440 (full output, the default) or 1080
//   1920 x 1080 output: 1080 only
//   any other output:   unavailable
// 720-line interpolation is no longer offered.
#include "graphics/native_gpu/upscaler/frameGenGuard.h"

#include <cstdint>

namespace NativeUpscaler::FgQuality {

struct Options {
	uint32_t lines[2] {};
	uint32_t count = 0;
	constexpr bool Has(uint32_t l) const {
		for (uint32_t i = 0; i < count; i++) {
			if (lines[i] == l) return true;
		}
		return false;
	}
};
// The offered interpolation heights, full output first.
constexpr Options Allowed(uint32_t out_h) {
	if (out_h == 2160) return {{2160, 1440}, 2};
	if (out_h == 1440) return {{1440, 1080}, 2};
	if (out_h == 1080) return {{1080, 0}, 1};
	return {};
}
constexpr bool Valid(uint32_t out_h, uint32_t lines) {
	return lines != 0 && Allowed(out_h).Has(lines);
}
constexpr uint32_t Full(uint32_t out_h) {
	return Allowed(out_h).count != 0 ? out_h : 0;
}
// Only an absent choice defaults to full output. Zero returned here means unavailable.
constexpr uint32_t Resolve(uint32_t out_h, uint32_t requested) {
	return requested == 0 ? Full(out_h) : Valid(out_h, requested) ? requested : 0;
}
// The PS menu's Frame generation row: Off (0) -> full -> reduced -> Off for step > 0, the reverse for step < 0.
constexpr uint32_t Step(uint32_t out_h, uint32_t current, int step) {
	const Options o = Allowed(out_h);
	if (o.count == 0) return 0;
	uint32_t at = 0; // 0 off, i + 1 lines[i]
	for (uint32_t i = 0; i < o.count; i++) {
		if (o.lines[i] == current) at = i + 1;
	}
	const uint32_t n = o.count + 1;
	at = (at + (step < 0 ? n - 1 : 1)) % n;
	return at == 0 ? 0 : o.lines[at - 1];
}
// Width at `lines` for an output: the same floor the presenter's working target and fg_hudless.s's downsample use.
constexpr uint32_t Width(uint32_t out_w, uint32_t out_h, uint32_t lines) {
	if (out_h == 0 || lines == 0) return 0;
	return lines >= out_h ? out_w : static_cast<uint32_t>(static_cast<uint64_t>(out_w) * lines / out_h);
}
// The presenter's working height: 0 at full output (FSR interpolates the real frames themselves), else `lines`.
constexpr uint32_t WorkingHeight(uint32_t out_h, uint32_t lines) {
	return lines != 0 && lines < out_h ? lines : 0;
}
// Guide planes (FSR's maxRenderSize) hold the render resolution wherever the profile's guide capacity allows it and
// never more lines than FSR interpolates (frame interpolation expects renderSize <= displaySize). The packing keeps
// FgEmit's integer reduction: factor = ceil(render_h / limit).
constexpr uint32_t GuideLimit(uint32_t fg_lines, uint32_t profile_lines) {
	return fg_lines < profile_lines ? fg_lines : profile_lines;
}

// The physical source may need downsampling even for full-resolution HLX output.
// A smaller or differently shaped source must never silently change FSR displaySize.
constexpr bool MatchesSource(uint32_t source_w, uint32_t source_h, uint32_t lines) {
	return lines != 0 && source_h >= lines && Width(source_w, source_h, lines) == lines * 16u / 9u;
}

// ---- What one configuration allocates ----
struct Plan {
	uint32_t out_w = 0, out_h = 0;          // the real frames (display buffers)
	uint32_t fg_w = 0, fg_h = 0;            // FSR displaySize: generated frames, HUD-less slots, optical flow source
	uint32_t render_w = 0, render_h = 0;    // the title's render size (guide source)
	uint32_t guide_w = 0, guide_h = 0;      // packed guide planes = FSR maxRenderSize
	uint32_t factor = 1;
	bool     working = false;               // the presenter downsamples each real frame to fg_w x fg_h
	constexpr bool Ok() const {
		return out_w != 0 && out_h != 0 && fg_w != 0 && fg_h != 0 && guide_w != 0 && guide_h != 0 && Valid(out_h, fg_h) && guide_w <= fg_w && guide_h <= fg_h;
	}
};
constexpr Plan MakePlan(uint32_t out_w, uint32_t out_h, uint32_t lines, uint32_t render_w, uint32_t render_h,
                        uint32_t profile_lines, uint32_t source_h = 0) {
	Plan p;
	if (out_w == 0 || !Valid(out_h, lines) || render_w == 0 || render_h == 0 || profile_lines == 0) return p;
	p.out_w    = out_w;
	p.out_h    = out_h;
	p.fg_h     = lines;
	p.fg_w     = Width(out_w, out_h, p.fg_h);
	p.render_w = render_w;
	p.render_h = render_h;
	p.factor   = FrameGenGuard::GuideFactor(render_h, GuideLimit(p.fg_h, profile_lines));
	p.guide_w  = FrameGenGuard::PackedExtent(render_w, p.factor);
	p.guide_h  = FrameGenGuard::PackedExtent(render_h, p.factor);
	// GTA can composite a lower HLX output into a physical 4K video-out buffer.
	p.working  = WorkingHeight(source_h ? source_h : out_h, lines) != 0;
	return p;
}

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t Align(uint64_t v, uint64_t a) {
	return (v + a - 1) / a * a;
}
// A Vulkan image's memory on the BC-250 (GFX10, RADV): large 2D images use 64 KiB swizzle blocks, so each level is
// padded to whole blocks (128 x 128 texels at 4 bytes, 256 x 256 at 1). Small levels are counted as one whole block:
// this overestimates them, never underestimates. The presenter logs the driver's actual requirements beside it.
constexpr uint64_t ImageBytes(uint32_t w, uint32_t h, uint32_t bpp, uint32_t levels = 1) {
	uint32_t bw = 128, bh = 128;
	switch (bpp) {
		case 1: bw = 256; bh = 256; break;
		case 2: bw = 256; bh = 128; break;
		case 4: bw = 128; bh = 128; break;
		case 8: bw = 128; bh = 64; break;
		default: bw = 64; bh = 64; break;
	}
	uint64_t total = 0;
	for (uint32_t l = 0; l < levels; l++) {
		const uint32_t lw = w >> l != 0 ? w >> l : 1, lh = h >> l != 0 ? h >> l : 1;
		total += Align(Align(lw, bw) * Align(lh, bh) * bpp, 0x10000);
	}
	return total;
}
// FidelityFX's full mip chain (mipCount 0 in the SDK table): 1 + floor(log2(max(w, h))).
constexpr uint32_t FullMips(uint32_t w, uint32_t h) {
	uint32_t m = w > h ? w : h, n = 1;
	while (m > 1) {
		m >>= 1;
		n++;
	}
	return n;
}

struct FlowGrid {
	uint32_t width, height, vectors_w, vectors_h;
};
constexpr FlowGrid OpticalFlow(uint32_t w, uint32_t h, uint32_t divisor) {
	if (!divisor) return {};
	const uint32_t fw = w / divisor ? w / divisor : 1, fh = h / divisor ? h / divisor : 1;
	return {fw, fh, (fw + 7) / 8, (fh + 7) / 8};
}

struct Params {
	uint32_t sets          = 6;     // NativeUpscaler::kFgSets guide sets, each with its own HUD-less slot
	uint32_t planes        = 2;     // depth and motion per set (4 while calibrating)
	bool     hudless       = true;  // the profile names its UI composite (GTA VI)
	bool     external      = true;  // fixed 2x with HUD-less: two alternating HUD-less images replace the SDK's history copy
	uint32_t flow_divisor  = 2;     // KYTY_FRAMEGEN_OPTICAL_FLOW_DIVISOR
	bool     mv_check      = false; // KYTY_FRAMEGEN_MV_CHECK (off on the live GTA routes)
	uint32_t generated     = 2;     // presenter frames at the FG size (shown + being generated)
	uint32_t backbuffer_bpp = 4;    // A2B10G10R10 / R8G8B8A8
};

struct Bytes {
	uint64_t native_guides = 0, native_hudless = 0;            // the KFD guide buffer (GTT, exported as a DMA-BUF)
	uint64_t fi_display = 0, fi_render = 0, fi_shared = 0;     // FSR 3.1 frame interpolation (SDK resource table)
	uint64_t optical_flow = 0;                                 // FidelityFX optical flow and its shared vectors
	uint64_t images = 0;                                       // Kyty's depth, motion, flow colour, HUD-less, working images
	uint64_t generated = 0;                                    // presenter frames holding generated images
	constexpr uint64_t Native() const { return native_guides + native_hudless; }
	constexpr uint64_t Presenter() const { return fi_display + fi_render + fi_shared + optical_flow + images + generated; }
	constexpr uint64_t Total() const { return Native() + Presenter(); }
};

// Native guide buffer: exactly FgInit's layout (pitch 256-byte aligned, each plane and slot 64 KiB aligned).
constexpr uint64_t GuidePlaneBytes(const Plan& p) {
	return Align(Align(static_cast<uint64_t>(p.guide_w) * 4u, 256) * p.guide_h, 0x10000);
}
constexpr uint64_t HudlessSlotBytes(const Plan& p) {
	return Align(static_cast<uint64_t>(p.fg_w) * p.fg_h * 4u, 0x10000);
}

constexpr Bytes Estimate(const Plan& p, const Params& k = {}) {
	Bytes b;
	if (!p.Ok() || !k.flow_divisor) return b;
	b.native_guides  = GuidePlaneBytes(p) * k.planes * k.sets;
	b.native_hudless = k.hudless ? HudlessSlotBytes(p) * k.sets : 0;
	const uint32_t gw = p.guide_w, gh = p.guide_h, dw = p.fg_w, dh = p.fg_h;
	// ffx_frameinterpolation.cpp internalSurfaceDesc: five R32_UINT and one R8G8 at maxRenderSize; the inpainting
	// pyramid (RGBA16F, displaySize / 2, full chain) and mask (R8) at displaySize; the previous interpolation source
	// at displaySize unless Kyty's external history replaces it.
	b.fi_render  = 5 * ImageBytes(gw, gh, 4) + ImageBytes(gw, gh, 2);
	b.fi_display = ImageBytes(dw / 2, dh / 2, 8, FullMips(dw / 2, dh / 2)) + ImageBytes(dw, dh, 1) +
	               (k.hudless && k.external ? 0 : ImageBytes(dw, dh, k.backbuffer_bpp));
	// Shared resources: dilated depth (R32F), dilated motion (RG16F), reconstructed previous depth (R32_UINT).
	b.fi_shared = 3 * ImageBytes(gw, gh, 4);
	// Optical flow at the flow colour's size: two R8 luma pyramids (7 levels), two R16G16 vector pyramids (7 levels)
	// at 1/8 of it, the shared vector field; the histograms are 1-line textures (one block each).
	const auto [fw, fh, vw, vh] = OpticalFlow(dw, dh, k.flow_divisor);
	uint64_t       vectors = 0;
	for (uint32_t l = 0, w = vw, h = vh; l < 7; l++, w = (w + 1) / 2, h = (h + 1) / 2) vectors += ImageBytes(w, h, 4);
	b.optical_flow = 2 * ImageBytes(fw, fh, 1, 7) + 2 * vectors + ImageBytes(vw, vh, 4) + 4 * 0x10000;
	// Kyty's images: depth (R32F) and motion (RG16F) at the guide size, the HUD-less images, the working copy of
	// the real frame (skipped in fixed 2x strict HUD-less where INPAINTING samples the full composite directly),
	// and the motion-vector check's images. Optical flow samples HUD-less/real directly (no flow_color image).
	b.images = ImageBytes(gw, gh, 4) * 2 +
	           (k.hudless ? ImageBytes(dw, dh, k.backbuffer_bpp) * (k.external ? 2 : 1) : 0) +
	           (p.working && !(k.hudless && k.external) ? ImageBytes(dw, dh, k.backbuffer_bpp) : 0) +
	           (k.mv_check ? 2 * ImageBytes(gw, gh, k.backbuffer_bpp) + ImageBytes(gw, gh, 1) + ImageBytes(gw, gh, 4) : 0);
	b.generated = ImageBytes(dw, dh, k.backbuffer_bpp) * k.generated;
	return b;
}

// What frame generation needs beyond its sized resources: FidelityFX's pipelines, descriptor pools and constant ring,
// the backend's scratch, RADV's per-context state. Measured on the BC-250 (helix-pssr-native-20261214.md, PSSR FG
// runs 133312 / 133458 / 133710): FG cost 250-330 MiB of MemAvailable against FG off while its sized resources at
// 720 working lines are 98 MiB (this model). 330 - 98 = 232, rounded up.
constexpr long kFixedOverheadMiB = 256;
constexpr long NeedMiB(const Bytes& b, bool native_allocated = false) {
	const uint64_t sized = native_allocated ? b.Presenter() : b.Total();
	if (!sized) return -1;
	return kFixedOverheadMiB + static_cast<long>((sized + kMiB - 1) / kMiB);
}

// Only count successful generated -> real presents once per increasing GPU boundary.
// A repeat, a missing tag or a lost generator must not supply evidence for a new quality.
struct PairTracker {
	uint64_t pending = 0, last = 0;
	bool Present(uint64_t id, bool generated, bool valid) {
		const bool matched = valid && !generated && id > last && id == pending;
		pending = generated && valid ? id : 0;
		if (matched) last = id;
		return matched;
	}
};

// ---- Live quality change without a helper or title change (the TAA live route; PssrLive has its own) ----
// Drain frame generation, start it at the new height, prove real/generated pairs at exactly that height, else restore
// the previous height. Never substitutes another height: a refused or failed start restores the committed one.
enum class SwitchAction { None, StopFg, StartFg, Commit, Rollback, Failed };
struct SwitchInput {
	double   now = 0;
	bool     fg_idle = false;     // native buffers and the presenter's generator are released
	bool     fg_on = false;       // the FG setting is on
	bool     fg_failed = false;   // the native allocation failed
	bool     mem_blocked = false; // the memory guard refused the start
	uint32_t live_lines = 0;      // the presenter's FSR displaySize height (0: no generator)
	uint64_t pairs = 0;           // presented real/generated pairs
};
struct Switch {
	enum class Phase { Idle, Drain, Verify, Failed };
	uint32_t    committed = 0, target = 0; // FG interpolation lines, 0 = off
	Phase       phase = Phase::Idle;
	bool        rollback = false;
	double      deadline = 0;
	uint64_t    pairs_at = 0;
	const char* reason = "";

	bool Pending() const { return phase == Phase::Drain || phase == Phase::Verify; }
	// Enabling from Off also needs proof. A failed initial start drains back to Off.
	// `force`: allow re-draining at the same height when switching FG backends (e.g. FSR 3 -> MAKO Flow).
	bool Request(uint32_t out_h, uint32_t lines, bool force = false) {
		if (phase != Phase::Idle || !Valid(out_h, lines) || (!force && lines == committed)) return false;
		target   = lines;
		rollback = false;
		reason   = "";
		phase    = Phase::Drain;
		deadline = 0;
		return true;
	}
	SwitchAction Fail(const char* why) {
		reason = why;
		if (rollback) {
			phase = Phase::Failed;
			return SwitchAction::Failed;
		}
		rollback = true;
		target   = committed;
		phase    = Phase::Drain;
		deadline = 0;
		return SwitchAction::Rollback;
	}
	SwitchAction Step(const SwitchInput& in) {
		switch (phase) {
			case Phase::Idle:
			case Phase::Failed: return SwitchAction::None;
			case Phase::Drain:
				if (!deadline) deadline = in.now + 10;
				if (in.now > deadline) {
					// Buffers that do not drain are never reused or freed under the GPU: stop for good.
					reason = "Frame generation did not drain safely.";
					phase  = Phase::Failed;
					return SwitchAction::Failed;
				}
				if (in.fg_on) return SwitchAction::StopFg;
				if (!in.fg_idle) return SwitchAction::None;
				if (!target) {
					phase = Phase::Idle;
					return SwitchAction::Commit;
				}
				phase    = Phase::Verify;
				pairs_at = in.pairs;
				deadline = in.now + 12;
				return SwitchAction::StartFg;
			case Phase::Verify:
				if (in.mem_blocked) return Fail("Insufficient memory or GTT headroom for this frame generation quality.");
				if (in.fg_failed) return Fail("Frame generation could not allocate at this quality.");
				if (in.now > deadline) return Fail("No real/generated pairs at the requested quality.");
				if (!in.fg_on || in.live_lines != target) {
					pairs_at = in.pairs;
					return SwitchAction::None;
				}
				if (in.pairs < pairs_at + 3) return SwitchAction::None;
				committed = target;
				phase     = Phase::Idle;
				return SwitchAction::Commit;
		}
		return SwitchAction::None;
	}
};

} // namespace NativeUpscaler::FgQuality
