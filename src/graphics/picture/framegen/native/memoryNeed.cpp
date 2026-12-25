#include "graphics/picture/framegen/native/memoryNeed.h"

#include "graphics/picture/framegen/fidelityFxBytes.h"

namespace Picture::FrameGen::NativeMotion {

uint64_t BytesFor(Size frame, Size guides) {
	return 2 * ImageBytes(frame, 4) + 2 * ImageBytes(guides, 4) + ImageBytes({1, 1}, 4);
}

} // namespace Picture::FrameGen::NativeMotion
