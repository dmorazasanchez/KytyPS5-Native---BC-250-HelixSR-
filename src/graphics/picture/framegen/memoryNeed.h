// How much memory frame generation takes for a choice, beside its guide buffer: the question before a start needs all of it. What the generators
// themselves take each says itself (fsr3/memoryNeed.h, mako/memoryNeed.h, held against what they then allocate by picture_generator_tests).
#pragma once
#include "graphics/picture/base/base.h"
#include "graphics/picture/framegen/fsr3/settings.h"
#include "graphics/picture/framegen/generatorChoice.h"
#include "graphics/picture/framegen/mako/settings.h"

namespace Picture::FrameGen {

struct GeneratorAsk {
	Choice choice;
	bool   program = false;     // MAKO FG's own program, not Kyty's runtime for its model
	bool   kfd     = false;     // FSR 3 running natively on KFD compute (lower memory footprint than Vulkan FSR 3)
	Size   output {};           // of the pictures
	Size   guides {};           // the largest plane of depth and motion; 0 x 0: it reads none
	bool   without_hud = false; // the title's frames come without their HUD too
	Fsr3::Settings        fsr3; // of the generator that is chosen; the others' do not matter
	Mako::RuntimeSettings mako;
};
// The generator, and the frames that wait for it in the presenter's pool. Not counted: pipelines, and what the driver keeps beside an image.
uint64_t GeneratorBytes(const GeneratorAsk& ask);

} // namespace Picture::FrameGen
