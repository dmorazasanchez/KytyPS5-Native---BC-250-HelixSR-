// Kyty frame generation, presenter side: MAKO FG (by Eugenio Segala, github.com/eugeniosegala/MAKO), through Etisare's
// in-process runtime only (makoRuntime.h; Etisare dev 87cdc327f and follow-ups, imported 2026-12-18). Upstream's
// external-program route (mako-fg-host, its Generator, pacing modes) is not ported: only the types the in-process
// runtime and the presenter share are declared here.
//
// Switch: KYTY_FRAMEGEN=mako (off by default, opt-in, experimental). Needs the title's frame generation guides (motion
// vectors and depth, nativeUpscaler.h FgTake) and the user's MAKO FG package (KYTY_MAKO_FG_PACKAGE). Not offered on the
// PSSR route: its guide hand-off (MatchFgOfferLocked) is FSR 3 only.
#pragma once

#include "graphics/host_gpu/graphicContext.h"

#include <cstdint>
#include <memory>

namespace Libs::Graphics {
class CommandScheduler;
struct SubmitInfo;
} // namespace Libs::Graphics

namespace Libs::Graphics::MakoFrameGen {

struct FrameRef {
	vk::ImageView view   = nullptr;
	vk::Extent2D  extent {};
	bool          hdr    = false; // BT.2100 PQ in A2B10G10R10
	bool          linear = false; // linear SDR values
	vk::Format    format = vk::Format::eUndefined;
	uint64_t      guides = 0; // the frame's guide boundary (Frame::fg_boundary)
	vk::Image     image  = nullptr; // the view's image (KYTY_MAKO_FG_DUMP copies the output from it)
};

// Kyty's own runtime (makoRuntime.h), held by the presenter (swapchain.cpp TryMakoFrameGen).
class Local;
struct LocalDeleter {
	void operator()(Local* p) const;
};
using LocalPtr = std::unique_ptr<Local, LocalDeleter>;

} // namespace Libs::Graphics::MakoFrameGen
