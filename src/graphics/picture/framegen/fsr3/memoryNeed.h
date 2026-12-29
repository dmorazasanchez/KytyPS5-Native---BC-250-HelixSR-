// What the generator will take of the memory, before it is made: for whoever decides whether it fits. No Vulkan.
#pragma once
#include "graphics/picture/base/base.h"
#include "graphics/picture/framegen/fsr3/settings.h"

namespace Picture::FrameGen::Fsr3 {

// For frames of `frame`, depth and motion of at most `guides` (GuideFrame::capacity_w, _h), a title with pictures without HUD, and a cadence.
// Kyty's images, FidelityFX's, and what FidelityFX keeps in the process. Not in it: the guide buffer (the native side's), the generated frames
// (the presenter's), shader code and what the driver adds to an image. The frames' format makes no difference: every one that is taken has 4
// bytes a pixel.
uint64_t BytesFor(const Settings& settings, Size frame, Size guides, bool without_hud, bool dynamic);
// Native KFD compute FSR 3.1.4 path: reads guides and HUD-less frames directly from guest/KFD VA (no Vulkan backend/FrameInputs/WorkingSize/4K hudless).
uint64_t KfdBytesFor(const Settings& settings, Size frame, Size guides);

} // namespace Picture::FrameGen::Fsr3
