// The switches of the FSR 3 frame generator: the KYTY_FRAMEGEN_* variables, read once, as the generator's settings.
#pragma once
#include "graphics/picture/framegen/fsr3/settings.h"

namespace Picture::Control {

const Picture::FrameGen::Fsr3::Settings& ReadFsr3Settings(); // from this process's environment, at the first call. Any thread

bool KfdFrameGenWanted(); // same backend choice for the memory budget and the presenter

// The same from any set of variables; `variable` gives null for one that is not set.
Picture::FrameGen::Fsr3::Settings ParseFsr3Settings(const char* (*variable)(const char* name));

} // namespace Picture::Control
