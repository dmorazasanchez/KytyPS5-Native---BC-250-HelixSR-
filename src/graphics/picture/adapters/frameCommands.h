// The GPU work of one frame around the upscaler: the game's images into the upscaler's, its picture into the game's, and what is written
// when there is none. Every image is read and written through the game's own descriptor, so the hardware does the tiling and compression.
#pragma once
#include <array>
#include <cstdint>

#include "graphics/picture/adapters/frameFit.h"
#include "graphics/picture/gpu/emit.h"
#include "graphics/picture/gpu/motionReconstruct.h"

namespace Picture::Adapters {

// The upscaler's images by role: what each can hold, and its descriptor.
struct UpscalerImages {
	const Planes&                              plane;
	const std::array<Gpu::Texture, kResCount>& image;
};

// Where the tables of a frame go: the entries of its slot, id % Gpu::kSlots. They may be written at once because the GPU has long passed the frame
// that had the slot before, kSlots ids ago; nobody asks whether it has, but for PSSR's packets (Pssr::OutputSlots, Upscale::FrameWorker::SlotRead).
// At the TAA of a game whose last pass is upscaled (composite/handover.h) the ids are of a count apart, so a slot can be another frame's as well:
// what is written there lies in sets that only this way uses then (Early, EarlyMv, EarlyMask, Passthrough).
struct FrameTables {
	const Gpu::ControlPage& page;
	uint32_t                slot; // the frame's id % Gpu::kSlots
	bool                    compute_ring;
	unsigned                used = 0; // of the slot's own tables; frame generation's guides take theirs from here too

	Gpu::TableRef Take(unsigned n = 1) { // n tables in a row
		const Gpu::TableRef at {Gpu::SetId::Slot, slot * Gpu::kTablesPerSlot + used};
		used += n;
		return at;
	}
	[[nodiscard]] Gpu::TableRef Own(Gpu::SetId set) const { return {set, slot}; } // of a set with one entry a frame
};
// The most a frame takes: 2 for the guides, 5 inputs, 2 for the output, 1 for the game's history when that is not stretched.
static_assert(Gpu::kTablesPerSlot == 2 + 5 + 2 + 1);

// ---- Into the upscaler ----

enum class SceneFilter : uint8_t {
	None,
	Specks, // each pixel no brighter and no darker than its eight neighbours
	Glints, // the same against the second brightest: two bright pixels side by side go too
};
struct InputPlan {
	bool                                  view_depth = false;   // the game's depth is a distance: turned into reversed Z on the way
	const Gpu::MotionReconstruct::Params* rebuilt    = nullptr; // set: the motion image holds moving objects only, a program fills in the rest
	SceneFilter                           filter     = SceneFilter::None;
};
// The images of a frame that CheckFit has let through. An image that is the upscaler's already (it was copied earlier in the frame) is left
// alone; a mask that the game does not have is cleared.
void EmitInputs(Gpu::Words& out, FrameTables& at, const CapturedFrame& s, const UpscalerImages& to, const InputPlan& plan);

// Depth and motion where the game's TAA reads them, before the last pass comes: by then the game has used their memory for something else.
void EmitEarlyGuides(Gpu::Words& out, const FrameTables& at, const CapturedFrame& s, const UpscalerImages& to, const InputPlan& plan);
// The same for the game's mask.
void EmitEarlyMask(Gpu::Words& out, const FrameTables& at, const CapturedFrame& s, const UpscalerImages& to);
// In place of the game's TAA, when the upscaler works at the last pass: the scene as it is, times the exposure the TAA would have applied.
// `glint_rank`: 0, or no pixel brighter than its n-th brightest neighbour.
void EmitSceneCopy(Gpu::Words& out, const FrameTables& at, const CapturedFrame& s, uint32_t glint_rank);
// Beside a TAA that runs: the same scene times that exposure, into the upscaler's own colour image, which is that large (composite/effectsPass.h).
void EmitExposedScene(Gpu::Words& out, const FrameTables& at, const CapturedFrame& s, const UpscalerImages& to);

// ---- Out of it ----

enum class OutputWay : uint8_t {
	Copy,
	Stretch,              // the upscaler's picture is smaller than the game's output
	TimesExposure,        // the upscaler was given the colours before the TAA's exposure; alpha 1, as such a TAA writes it
	StretchTimesExposure, // both
	Expand,               // it was given compressed colours
};
// Its picture into the game's output, and into the history of the game's TAA when the frame has one: work for behind the gate, that the GPU
// skips unless the upscaler has answered. `plain_if_failed`: when it has not, the scene is scaled into both instead, into the output with the
// exposure where the picture would have got it (otherwise they keep what the game's own pass wrote, or the last frame).
void EmitOutput(Gpu::Words& out, FrameTables& at, const CapturedFrame& s, const UpscalerImages& from, OutputWay way, bool plain_if_failed);

// Before the draw of the game's last pass, which reads the upscaler's image itself: when no picture has come, this frame's scene is scaled into that image,
// ready to be read by what follows. Otherwise the draw would show the last frame's.
void EmitLastPassStandIn(Gpu::Words& out, FrameTables& at, const CapturedFrame& s);

// A frame's scene stretched onto the top left `size` of `output`, with its jitter taken out: the way without an upscaler. Edges still flicker, for each frame shows other
// samples; only a temporal pass can change that.
void EmitPlainScale(Gpu::Words& out, const FrameTables& at, Gpu::TableRef table, const Gpu::Texture& scene, const Upscale::FrameNumbers& n, const Gpu::Texture& output,
                    Size size);

// Inline native upscaler (QSSR): converts only the input roles that have a scratch target in `to.image` (zero-copy roles are skipped). True if any dispatch ran.
bool EmitInlinePre(Gpu::Words& out, FrameTables& at, const CapturedFrame& s, const UpscalerImages& to, const InputPlan& plan);
// Inline native upscaler (QSSR): unconditionally copies/scales/exposes `from.image[kOutput]` into the game's output (and raster history if present).
void EmitInlinePost(Gpu::Words& out, FrameTables& at, const CapturedFrame& s, const UpscalerImages& from, OutputWay way);

} // namespace Picture::Adapters
