#include "graphics/picture/adapters/pssr/packetFrame.h"

#if defined(__linux__)
#include <limits>

namespace Picture::Adapters::Pssr {

CapturedFrame FrameOf(const Request& r, const Extension& e, const FrameExtras& extras) {
	const bool    reversed = (r.flags & Packet::kReverseDepth) != 0;
	const bool    infinite = InfiniteFar(e);
	CapturedFrame s;
	s.id         = extras.id;
	s.source_id  = e.dispatch_id != 0 ? e.dispatch_id : extras.number;
	s.packet     = extras.packet;
	s.stage      = kPssrStage;
	s.pssr_flags = UpscalerFlags(r, extras.compress, extras.auto_exposure) | (infinite ? Upscale::kInfinite : 0u);
	s.pssr_pack  = PackMode(extras.shadow_repair, extras.compress);
	if (extras.compress) s.pssr_exposure = Tex(r.exposure);
	if (HasExposureImage(r)) s.pssr_raw_exposure = Tex(r.exposure);
	s.res[kColor]  = {0, Tex(r.input), true};
	s.res[kDepth]  = {0, Tex(r.depth), true};
	s.res[kMotion] = {0, Tex(r.motion), true};
	s.res[kOutput] = {0, Tex(r.output), true};

	auto& n           = s.n;
	n.jitter[0]       = r.jitter[0];
	n.jitter[1]       = r.jitter[1];
	n.motion_scale[0] = r.motion_scale[0];
	n.motion_scale[1] = r.motion_scale[1];
	n.render          = {r.width, r.height};
	n.output          = {e.context_width, e.context_height};
	n.pre_exposure    = r.pre_exposure;
	n.fov_y           = extras.fov_y;
	n.metres_per_unit = 1.0f;
	n.output_scale    = 1.0f;
	// The packet's depth range is not known to be in metres, so the upscaler gets the profile's planes, exchanged as reversed depth wants
	// them. Without a far plane there is nothing to exchange: FidelityFX then takes the largest float for near, and the near plane for far.
	n.near_plane = infinite && reversed ? std::numeric_limits<float>::max() : extras.far_plane;
	n.far_plane  = infinite && reversed ? e.depth_range[0] : extras.near_plane;
	// Frame generation only orders surfaces by distance: the packet's own planes serve it.
	if ((e.present & Packet::kHasDepthRange) != 0 && reversed && Packet::Finite2(e.depth_range)) {
		s.pssr_range[0] = e.depth_range[0];
		s.pssr_range[1] = e.depth_range[1];
	}
	return s;
}

bool Serves(const MadeFor& made, const CapturedFrame& s) {
	const Size& render = s.n.render;
	const bool  size   = made.smaller_too ? render.w <= made.render.w && render.h <= made.render.h : render == made.render;
	return size && made.output == s.n.output && made.flags == s.pssr_flags;
}

} // namespace Picture::Adapters::Pssr
#endif
