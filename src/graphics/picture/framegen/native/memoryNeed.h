// What the generator will take of the memory, before it is made. No Vulkan.
#pragma once
#include "graphics/picture/base/base.h"

namespace Picture::FrameGen::NativeMotion {

// For frames of `frame` and depth of at most `guides` (GuideFrame::capacity_w, _h): two pictures and two depths in turn, and the cut's verdict. The motion
// is read where it lies. Not in it: the guide buffer (the native side's), the generated frames (the presenter's), pipelines.
uint64_t BytesFor(Size frame, Size guides);

} // namespace Picture::FrameGen::NativeMotion
