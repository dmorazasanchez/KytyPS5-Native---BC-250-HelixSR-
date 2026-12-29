#include "graphics/picture/framegen/fsr3/memoryNeed.h"

#include "graphics/picture/framegen/fidelityFxBytes.h"
#include "graphics/picture/framegen/fsr3/generatorRules.h"

namespace Picture::FrameGen::Fsr3 {

uint64_t BytesFor(const Settings& settings, Size frame, Size guides, bool without_hud, bool dynamic) {
	const bool shrunk = IsShrunk(frame, settings.working_height);
	const Size made   = shrunk ? ShrunkSize(frame, settings.working_height) : frame; // the size it generates at
	const Size flow   = FlowSize(made, settings.flow_divisor);

	uint64_t bytes = BackendBytes(3) + OpticalFlowBytes(flow) + InterpolationBytes(made, guides);
	bytes += 2 * ImageBytes(guides, 4);                                                                // FrameInputs: depth and motion
	if (dynamic || !settings.flow_from_frame) bytes += ImageBytes(flow, 4);                             // its picture for optical flow
	if (without_hud) bytes += 2 * ImageBytes(made, 4) + (shrunk ? ImageBytes(frame, 4) : 0);            // the frames without HUD
	if (dynamic ? settings.motion_check_dynamic : settings.motion_check) bytes += 3 * ImageBytes(guides, 4) + ImageBytes(guides, 1); // MotionCheck
	if (shrunk) bytes += (dynamic ? 3 : 2) * ImageBytes(made, 4);                                       // WorkingSize
	return bytes;
}

uint64_t KfdBytesFor(const Settings& settings, Size frame, Size guides) {
	const bool shrunk = IsShrunk(frame, settings.working_height);
	const Size made   = shrunk ? ShrunkSize(frame, settings.working_height) : frame;
	const Size flow   = {made.w / 2, made.h / 2};

	constexpr uint64_t kArenaBytes = 4ull << 20u;
	return kArenaBytes + OpticalFlowBytes(flow) + InterpolationBytes(made, guides) +
	       3 * ImageBytes(made, 4) + ImageBytes(flow, 4); // input_buf + output_buf + scene + small
}

} // namespace Picture::FrameGen::Fsr3
