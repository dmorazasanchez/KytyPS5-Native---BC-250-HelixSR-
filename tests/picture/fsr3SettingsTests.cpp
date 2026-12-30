#include "graphics/picture/control/fsr3Settings.h"
#include "picture/check.h"

#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

namespace {
using Picture::Control::ParseFsr3Settings;
using Picture::FrameGen::Fsr3::Settings;

std::map<std::string, std::string> g_variables; // a function pointer has no state of its own

Settings With(std::map<std::string, std::string> variables) {
	g_variables.clear();
	for (auto& [k, v]: variables) g_variables["KYTY_FRAMEGEN_" + k] = v;
	return ParseFsr3Settings([](const char* name) -> const char* {
		const auto it = g_variables.find(name);
		return it == g_variables.end() ? nullptr : it->second.c_str();
	});
}
} // namespace

PICTURE_TEST(Fsr3SettingsReadOnce) { // the plan for its memory and the generator itself ask at different times, and have to get the same
	setenv("KYTY_FRAMEGEN_WORKING_HEIGHT", "1080", 1);
	const auto& first = Picture::Control::ReadFsr3Settings();
	setenv("KYTY_FRAMEGEN_WORKING_HEIGHT", "720", 1);
	CHECK(first.working_height == 1080 && Picture::Control::ReadFsr3Settings().working_height == 1080);
	unsetenv("KYTY_FRAMEGEN_WORKING_HEIGHT");
	setenv("KYTY_FRAMEGEN_KFD", "0", 1);
	CHECK(!Picture::Control::KfdFrameGenWanted());
	setenv("KYTY_FRAMEGEN_KFD", "1", 1);
	CHECK(Picture::Control::KfdFrameGenWanted() == first.dump.dir.empty());
	unsetenv("KYTY_FRAMEGEN_KFD");
	CHECK(Picture::Control::KfdFrameGenWanted() == first.dump.dir.empty());
}

PICTURE_TEST(Fsr3SettingsNothingSet) {
	const Settings s = With({}), as_declared;
	CHECK(s.flow_divisor == 2 && s.flow_from_frame && s.motion_check && !s.check_from_flow_copy && s.working_height == 0);
	CHECK(s.local_strength == 1.0f && s.local_low == 0.10f && s.local_high == 0.30f && s.edge && s.occluder && s.steady);
	CHECK(s.dump.dir.empty() && s.dump.frames == 3 && s.dump.at_seconds == std::vector<double> {90.0});
	CHECK(as_declared.flow_from_frame == s.flow_from_frame && as_declared.local_high == s.local_high && as_declared.dump.at_seconds == s.dump.at_seconds);
}

PICTURE_TEST(Fsr3SettingsSwitches) {
	CHECK(!With({{"FLOW_DIRECT", "0"}}).flow_from_frame && With({{"FLOW_DIRECT", ""}}).flow_from_frame);
	CHECK(!With({{"MV_CHECK", "0"}}).motion_check && With({{"MV_CHECK", "1"}}).motion_check);
	CHECK(!With({}).motion_check_dynamic && !With({{"MV_CHECK", "1"}}).motion_check_dynamic && !With({{"MV_CHECK", "0"}}).motion_check_dynamic);
	CHECK(With({{"MV_CHECK", "2"}}).motion_check && With({{"MV_CHECK", "2"}}).motion_check_dynamic);
	CHECK(!With({{"EDGE", "0"}}).edge && !With({{"PG", "0"}}).occluder && !With({{"STEADY", "0"}}).steady);
	const auto chain = With({{"MV_CHECK_CHAIN", "1"}, {"FLOW_DIRECT", "1"}});
	CHECK(chain.check_from_flow_copy && !chain.flow_from_frame); // the check then needs the copy
	CHECK(!With({{"MV_CHECK_CHAIN", "0"}}).check_from_flow_copy && !With({{"MV_CHECK_CHAIN", ""}}).check_from_flow_copy);
	CHECK(With({{"OPTICAL_FLOW_DIVISOR", "4"}}).flow_divisor == 4 && With({{"OPTICAL_FLOW_DIVISOR", "3"}}).flow_divisor == 2);
	for (const uint32_t lines: {720u, 1080u, 1440u}) CHECK(With({{"WORKING_HEIGHT", std::to_string(lines)}}).working_height == lines);
	CHECK(With({{"WORKING_HEIGHT", "900"}}).working_height == 0 && With({{"WORKING_HEIGHT", ""}}).working_height == 0);
}

PICTURE_TEST(Fsr3SettingsLocal) {
	const auto all = With({{"LOCAL", "0.5,0.2,0.4"}});
	CHECK(all.local_strength == 0.5f && all.local_low == 0.2f && all.local_high == 0.4f);
	const auto range = With({{"LOCAL", "7,0.5,0.4"}}); // no range; the strength is held to 1
	CHECK(range.local_strength == 1.0f && range.local_low == 0.10f && range.local_high == 0.30f);
	CHECK(With({{"LOCAL", "0"}}).local_strength == 0.0f && With({{"LOCAL", ""}}).local_strength == 1.0f);
}

PICTURE_TEST(Fsr3SettingsDump) {
	const auto s = With({{"DUMP", "/tmp/x"}, {"DUMP_AT", "120,30.5,x,7"}, {"DUMP_FRAMES", "99"}});
	CHECK(s.dump.dir == "/tmp/x" && s.dump.at_seconds == (std::vector<double> {30.5, 120.0}) && s.dump.frames == 12); // up to what is no number
	CHECK(With({{"DUMP_AT", "x"}}).dump.at_seconds == std::vector<double> {90.0} && With({{"DUMP_FRAMES", "0"}}).dump.frames == 1);
}
