#include "graphics/picture/control/fsr3Settings.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Picture::Control {
namespace {

using FrameGen::Fsr3::DumpSettings;
using FrameGen::Fsr3::Settings;
using Variable = const char* (*)(const char* name);

bool OnUnlessZero(const char* value) {
	return value == nullptr || value[0] != '0';
}

// "strength,low,high". A range that is none keeps the usual one; the strength counts all the same.
void ParseLocal(const char* value, Settings& s) {
	if (value == nullptr || *value == '\0') return;
	float strength = 0, low = s.local_low, high = s.local_high;
	std::sscanf(value, "%f,%f,%f", &strength, &low, &high);
	s.local_strength = std::clamp(strength, 0.0f, 1.0f);
	if (low >= 0.0f && high > low) {
		s.local_low  = low;
		s.local_high = high;
	}
}

DumpSettings ParseDump(Variable variable) {
	DumpSettings d;
	if (const char* v = variable("KYTY_FRAMEGEN_DUMP"); v != nullptr) d.dir = v;
	if (const char* v = variable("KYTY_FRAMEGEN_DUMP_AT"); v != nullptr) { // seconds[,seconds...]
		std::vector<double> at;
		for (const char* p = v; *p != '\0';) {
			char*        end = nullptr;
			const double s   = std::strtod(p, &end);
			if (end == p) break;
			at.push_back(s);
			p = *end == ',' ? end + 1 : end;
		}
		std::sort(at.begin(), at.end());
		if (!at.empty()) d.at_seconds = at;
	}
	if (const char* v = variable("KYTY_FRAMEGEN_DUMP_FRAMES"); v != nullptr) d.frames = std::clamp(std::atoi(v), 1, 12);
	return d;
}

} // namespace

Settings ParseFsr3Settings(Variable variable) {
	Settings    s;
	const char* divisor    = variable("KYTY_FRAMEGEN_OPTICAL_FLOW_DIVISOR");
	const char* chain      = variable("KYTY_FRAMEGEN_MV_CHECK_CHAIN");
	const char* height     = variable("KYTY_FRAMEGEN_WORKING_HEIGHT");
	s.flow_divisor         = divisor != nullptr && std::strcmp(divisor, "4") == 0 ? 4 : 2;
	const char* check      = variable("KYTY_FRAMEGEN_MV_CHECK"); // 0: never; 2: at the dynamic cadence too
	s.motion_check         = OnUnlessZero(check);
	s.motion_check_dynamic = check != nullptr && check[0] == '2';
	s.check_from_flow_copy = chain != nullptr && chain[0] == '1';
	s.flow_from_frame      = OnUnlessZero(variable("KYTY_FRAMEGEN_FLOW_DIRECT")) && !s.check_from_flow_copy; // (it needs that copy)
	const int lines        = height != nullptr ? std::atoi(height) : 0;
	s.working_height       = lines == 720 || lines == 1080 || lines == 1440 ? static_cast<uint32_t>(lines) : 0;
	ParseLocal(variable("KYTY_FRAMEGEN_LOCAL"), s);
	s.edge     = OnUnlessZero(variable("KYTY_FRAMEGEN_EDGE"));
	s.occluder = OnUnlessZero(variable("KYTY_FRAMEGEN_PG"));
	s.steady   = OnUnlessZero(variable("KYTY_FRAMEGEN_STEADY"));
	s.dump     = ParseDump(variable);
	return s;
}

bool KfdFrameGenWanted() {
	return OnUnlessZero(std::getenv("KYTY_FRAMEGEN_KFD")) && ReadFsr3Settings().dump.dir.empty();
}

const Settings& ReadFsr3Settings() {
	// (never freed: threads that run on while the process ends still ask)
	static const Settings& settings = *new Settings(ParseFsr3Settings([](const char* name) -> const char* { return std::getenv(name); }));
	return settings;
}

} // namespace Picture::Control
