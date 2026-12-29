#include "graphics/picture/framegen/memoryNeed.h"

#include "graphics/picture/framegen/fidelityFxBytes.h"
#include "graphics/picture/framegen/fsr3/memoryNeed.h"
#include "graphics/picture/framegen/mako/memoryNeed.h"
#include "graphics/picture/framegen/native/memoryNeed.h"

namespace Picture::FrameGen {

uint64_t GeneratorBytes(const GeneratorAsk& ask) {
	const uint64_t waiting = ImageBytes(ask.output, 4) * (ask.choice.dynamic ? 2 : 1); // (the dynamic cadence has one more waiting)
	switch (ask.choice.maker) {
		case Maker::None: break;
		case Maker::Fsr3:
			return waiting + (ask.kfd ? Fsr3::KfdBytesFor(ask.fsr3, ask.output, ask.guides)
			                          : Fsr3::BytesFor(ask.fsr3, ask.output, ask.guides, ask.without_hud, ask.choice.dynamic));
		case Maker::Mako:
			return waiting + (ask.program ? Mako::ProgramBytesFor(ask.output) : Mako::RuntimeBytesFor(ask.mako, ask.output, ask.guides, ask.without_hud));
		case Maker::NativeMotion: return waiting + NativeMotion::BytesFor(ask.output, ask.guides);
	}
	return 0;
}

} // namespace Picture::FrameGen
