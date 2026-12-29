// One frame's request to be upscaled as an adapter found it: the images by the game's own T#s, the numbers, and what the frame's way through
// the upscaler has decided about it so far.
#pragma once
#include <array>
#include <cstdint>
#include <iterator>
#include <optional>

#include "graphics/picture/adapters/fsr3Description.h"
#include "graphics/picture/gpu/image.h"
#include "graphics/picture/upscale/convention.h"
#include "graphics/picture/upscale/frame.h"

namespace Picture::Adapters {

// The first seven are in the dispatch description (fsr3Description.h); the last two are FSR3's own prepare_inputs
// outputs (named UAV bindings of that job), captured only as a cross-check of the input reads.
enum Res : unsigned { kColor, kDepth, kMotion, kExposure, kReactive, kComposition, kOutput, kDilatedMotion, kDilatedDepth, kResCount };
inline constexpr unsigned    kSourceCount        = 7;
static_assert(std::size(Fsr3Description::kImages) == kSourceCount);
inline constexpr const char* kNames[kResCount]   = {"r_input_color_jittered", "r_input_depth",
                                             "r_input_motion_vectors", "r_input_exposure",
                                             "r_reactive_mask",        "r_transparency_and_composition_mask",
                                             "rw_upscaled_output", "rw_dilated_motion_vectors", "rw_dilated_depth"};

struct Resource {
	uint64_t              handle = 0;
	Gpu::Texture          t {};
	bool                  present = false;
};
// CapturedFrame::stage: up to 4 the jobs of a game's FSR 3 seen so far (4: all, or a TAA, which is one pass), then these.
inline constexpr uint32_t kLastPassStage = 5; // the game's last pass, which shows the upscaler's picture
inline constexpr uint32_t kPssrStage     = 6; // a PSSR packet
struct CapturedFrame {
	uint64_t                   id = 0, params = 0, packet = 0, shader = 0;
	uint32_t                   stage = 0;
	Resource                   raster_history; // of a TAA that is a draw: its second target, kept up to date so that it can take over at any frame
	std::array<uint64_t, 4>    job_packets {}; // the packet of each checked job in the game's commands
	std::optional<bool>        for_upscaler;   // Kyty's upscaler takes the frame, or it does not: decided once, at its first pass, for all that follow. Not set: not yet
	bool                       passes_dropped = false; // its first passes were left out; the choice can change, or the memory come back, before the last one
	uint64_t                   run_packet = 0;   // of a TAA: the packet of its own run (`packet` can be a later pass's)
	bool                       again   = false; // the translation that captured or took it was thrown away: it waits once more, until the buffer is through
	bool                       refused = false; // of a game's FSR 3: a job of it is not what the profile says, so nobody takes it. What is not known of its images is not present
	int                        fg_set  = -1;   // the guide set that frame generation gets from it
	bool                       gated   = true; // false: a copy of the guides only: nothing is held back, and nothing is to be let go
	bool                       for_last_pass = false; // a TAA whose picture the last pass will show (composite/handover.h): its id is of a count apart
	bool                       keep_taa = false; // the game says that it needs its own TAA in this frame (Facts::Taa::keep_flag)
	bool                       compute_ring   = false; // the work is on a compute ring
	int                        dump = -1; // it is copied for a dump (run/dump.h): the number of that
	uint64_t                   source_id    = 0; // the number of the TAA's run, or of the packet
	bool                       early_guides = false; // its depth and motion are in the upscaler's images already
	bool                       live_camera  = false; // `camera` is the game's own of this frame, not the profile's
	Upscale::CameraPlanes      camera {};
	// Of a PSSR packet
	float                      pssr_range[2] {}; // the depth range it names, for frame generation's camera
	float                      pssr_fov = 0;     // the vertical field of view of the projection that was found to be its own; 0: none was
	uint32_t                   pssr_flags = 0;   // the flags an upscaler for it is made with (Pssr::UpscalerFlags)
	uint32_t                   pssr_pack  = 0;   // what the copy of its colours does besides copying (Pssr::PackMode)
	Gpu::Texture               pssr_exposure {}; // its exposure image, where that copy compresses
	Gpu::Texture               pssr_raw_exposure {}; // its exposure image whenever present, for native QSSR

	std::array<Resource, kResCount> res {};
	std::array<std::array<uint32_t, 2>, kResCount> dims {}; // the part of each image that this frame uses
	std::array<uint32_t, 4>    mv_view {}; // with Facts::RebuiltMotion: the descriptor of the view's constants
	Upscale::FrameNumbers n;
};

} // namespace Picture::Adapters
