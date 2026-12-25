#include "graphics/picture/control/frameRateCap.h"
#include "graphics/picture/control/imageOptionsCatalog.h"
#include "graphics/picture/control/statusLine.h"
#include "picture/check.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <string>
#include <utility>

using namespace Picture::Control;

namespace {
DisplayState At(int hz, int own_cap = -1, bool game_waits = false) {
	return {.refresh_hz = hz, .own_cap = own_cap, .game_waits = game_waits};
}
std::string Labels(const DisplayState& disp) {
	return CapLabel(-1, disp) + ", " + CapLabel(0, disp) + ", " + CapLabel(1, disp) + ", " + CapLabel(2, disp);
}
std::string Described(int cap, FrameGenMode framegen, const DisplayState& disp) {
	ImageSettings s;
	s.fps_cap  = cap;
	s.framegen = framegen;
	return CapDescription(s, disp);
}
std::string Status(int cap, const DisplayState& disp) {
	ImageSettings s;
	s.fps_cap              = cap;
	const std::string line = StatusLine(Resolve({}, s, disp, {}), {}, s, disp);
	return line.substr(line.find("cap"));
}
} // namespace

PICTURE_TEST(FrameRateCapIsSaidInFramesASecondOfTheTitlesRate) {
	CHECK(Labels(At(60, 1)) == "Game's own (30 fps), 60 fps, 30 fps, 20 fps");
	CHECK(Labels(At(90, 0)) == "Game's own (90 fps), 90 fps, 45 fps, 30 fps");
	CHECK(Labels(At(120, 2)) == "Game's own (40 fps), 120 fps, 60 fps, 40 fps");
	// 59.94 and 119.88 Hz
	CHECK(Labels(At(59, 1)) == Labels(At(60, 1)) && Labels(At(119, 1)) == Labels(At(120, 1)));
	CHECK(CapFps(75, 1) == 38 && CapFps(144, 2) == 48 && CapFps(89, 0) == 89); // (rates set by hand)
}

PICTURE_TEST(FrameRateCapOfAGameThatSetNoneHasNoNumber) {
	CHECK(Labels(At(60)) == "Game's own, 60 fps, 30 fps, 20 fps");
}

PICTURE_TEST(FrameRateCapWithoutARateNamesBoth) {
	CHECK(Labels(At(0, 1)) == "Game's own, 60 fps (120 in 120 Hz mode), 30 fps (60 in 120 Hz mode), 20 fps (40 in 120 Hz mode)");
	CHECK(CapFps(0, 0) == 0);
	// The catalog's numbers, which Decky shows as they stand, are those of the two rates.
	for (int cap = 0; cap <= 2; cap++) {
		CHECK(CapLabel(cap, {}) == std::to_string(CapFps(60, cap)) + " fps (" + std::to_string(CapFps(120, cap)) + " in 120 Hz mode)");
	}
}

PICTURE_TEST(FrameRateCapFollowsTheRateInPlay) { // the title turns its 120 Hz mode on and off, and sets a cap of its own
	CHECK(Status(1, At(60)) == "cap 30 fps");
	CHECK(Status(1, At(120)) == "cap 60 fps");
	CHECK(Status(1, At(60)) == "cap 30 fps");
	CHECK(Status(-1, At(60)) == "cap: Game's own");
	CHECK(Status(-1, At(60, 1)) == "cap: Game's own (30 fps)");
	CHECK(Status(-1, At(120, 2)) == "cap: Game's own (40 fps)");
	CHECK(Status(0, {}) == "cap: 60 fps (120 in 120 Hz mode)");
}

PICTURE_TEST(FrameRateCapSaysThatTheGameKeepsItsSpeed) {
	DisplayState disp = At(60, 1);
	CHECK(Described(0, FrameGenMode::Off, disp).find("too fast") != std::string::npos);
	disp.keeps_speed = true;
	const std::string kept = "The most frames per second the game may show. It keeps its normal speed above its own limit.";
	for (int cap = 0; cap <= kCap40; cap++) CHECK(Described(cap, FrameGenMode::Off, disp) == kept);
	CHECK(Described(-1, FrameGenMode::Off, disp) == "The limit the game sets itself.");
}

PICTURE_TEST(FrameRateCapKeepsItsValues) { // a menu file from before means the same
	const std::pair<const char*, int> values[] = {{"title", -1}, {"0", 0}, {"40", kCap40}, {"1", 1}, {"2", 2}};
	for (const auto& [value, cap]: values) {
		CHECK(OptionIndex(RowKey::FpsCap, value) == CapOption(cap) && CapAt(CapOption(cap)) == cap);
		CHECK(std::string(OptionValue(RowKey::FpsCap, CapOption(cap))) == value);
	}
	CHECK(OptionCount(RowKey::FpsCap) == static_cast<int>(std::size(values)));
}

PICTURE_TEST(FrameRateCapOffers40WhereTheScreenCanShowIt) {
	const auto steps = [](const DisplayState& disp, int step) {
		std::string all;
		int         cap = -1;
		do {
			all += std::to_string(cap) + " ";
			cap = StepCap(cap, step, disp);
		} while (cap != -1);
		return all;
	};
	DisplayState vrr120 = At(60, 1), mode120 = At(120, 2);
	vrr120.takes_40 = mode120.takes_40 = true;
	CHECK(steps(vrr120, 1) == "-1 0 3 1 2 " && steps(vrr120, -1) == "-1 2 1 3 0 ");
	for (const DisplayState& disp: {At(60, 1), At(90), mode120, At(120, 2), DisplayState {}}) {
		CHECK(steps(disp, 1) == "-1 0 1 2 " && steps(disp, -1) == "-1 2 1 0 ");
	}
	// Kept from another screen: it says what runs, and stepping goes on from its place.
	CHECK(CapLabel(kCap40, vrr120) == "40 fps" && CapLabel(kCap40, mode120) == "40 fps" && CapLabel(kCap40, At(120)) == "40 fps" && CapLabel(kCap40, {}) == "40 fps");
	CHECK(CapLabel(kCap40, At(60)) == "40 fps (now 30 fps)" && CapLabel(kCap40, At(90)) == "40 fps (now 30 fps)" && Status(kCap40, At(60)) == "cap 40 fps (now 30 fps)");
	CHECK(StepCap(kCap40, 1, At(60)) == 1 && StepCap(kCap40, -1, At(60)) == 0);
	const auto option = [](int cap, const DisplayState& disp) {
		ImageSettings s;
		s.fps_cap = cap;
		return Resolve({}, s, disp, {}).Row(RowKey::FpsCap).options[static_cast<size_t>(CapOption(kCap40))];
	};
	CHECK(option(-1, vrr120).ok && option(kCap40, vrr120).ok && option(kCap40, mode120).ok && !option(0, mode120).ok);
	for (const int cap: {-1, 0, kCap40}) CHECK(!option(cap, At(60)).ok && option(cap, At(60)).reason == "no_40");
}

PICTURE_TEST(FrameRateCapSaysWhatTwoTimesLeavesOfIt) {
	const std::string row = RowDescription(RowKey::FpsCap), own = "The limit the game sets itself.";
	const std::string half = " With frame generation at 2x the game itself draws at most ";
	for (const auto mode: {FrameGenMode::Fsr3, FrameGenMode::Mako, FrameGenMode::NativeMotion}) {
		// The pictures are paced: the game draws as often as the cap says, and what the screen has no refresh for is a computed one.
		CHECK(Described(0, mode, At(60)) == row && Described(0, mode, At(120)) == row && Described(-1, mode, At(60, 0)) == own);
		// KYTY_FRAMEGEN_PACE=0 at a fixed refresh rate: the game waits.
		CHECK(Described(0, mode, At(60, -1, true)) == row + half + "30.");
		CHECK(Described(0, mode, At(120, -1, true)) == row + half + "60.");
		CHECK(Described(-1, mode, At(60, 0, true)) == own + half + "30.");
		CHECK(Described(1, mode, At(60, -1, true)) == row);  // 30 of the game's and 30 computed fit into 60
		CHECK(Described(-1, mode, At(60, 1, true)) == own);  // the same, by the game's own cap
		CHECK(Described(-1, mode, At(60, -1, true)) == own); // not known
		CHECK(Described(0, mode, At(0, -1, true)) == row);   // not known
	}
	for (const auto mode: {FrameGenMode::Off, FrameGenMode::Fsr3Dynamic, FrameGenMode::MakoDynamic}) {
		CHECK(Described(0, mode, At(60, -1, true)) == row);
	}
}

// What a player reads in the menu and on the game's page counts in frames a second.
PICTURE_TEST(CatalogCountsNothingInRefreshes) {
	const auto plain = [](const char* text) {
		std::string t = text != nullptr ? text : "";
		std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return t.find("vblank") == std::string::npos && t.find("flip") == std::string::npos && t.find("refresh") == std::string::npos;
	};
	for (const auto& r: Catalog::kRows) {
		CHECK(plain(r.label) && plain(r.description));
		for (int i = 0; i < r.option_count; i++) CHECK(plain(r.options[i].label) && plain(r.options[i].description));
	}
	for (const auto& r: Catalog::kReasons) CHECK(plain(r.text));
}
