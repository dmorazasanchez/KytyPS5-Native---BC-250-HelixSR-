// A PSSR packet as a frame for the upscaler.
#pragma once
#include "graphics/picture/adapters/capturedFrame.h"
#include "graphics/picture/adapters/pssr/packetCheck.h"

namespace Picture::Adapters::Pssr {

// What the packet does not say.
struct FrameExtras {
	uint64_t id     = 0;
	uint64_t number = 0;            // of the packet, for a game whose packets carry none
	uint64_t packet = 0;            // its address
	bool     compress      = false; // the upscaler is a network for display colours, and the packet has an exposure image (HasExposureImage)
	bool     shadow_repair = false;
	bool     auto_exposure = false; // BaseSession
	float    near_plane = 0, far_plane = 0, fov_y = 0; // the game's camera as its profile has it, or a stand-in
};
// For a packet that UpscalerContract has let through. Its place in time (new history, milliseconds) is the route's to fill in.
CapturedFrame FrameOf(const Request& r, const Extension& e, const FrameExtras& extras);

// What the running upscaler was made for.
struct MadeFor {
	Size     render;        // its input images
	Size     output;        // of the game's PSSR context
	uint32_t flags = 0;
	bool     smaller_too = false; // it takes frames of any size up to `render`
};
bool Serves(const MadeFor& made, const CapturedFrame& s);

} // namespace Picture::Adapters::Pssr
