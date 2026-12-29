#include "graphics/picture/control/automaticStart.h"
#include "graphics/picture/control/optionRows.h"
#include "graphics/picture/control/imageOptionsCatalog.h"
#include "graphics/picture/control/settings.h"
#include "picture/check.h"

#include <atomic>
#include <cstring>
#include <iterator>
#include <string>
#include <thread>
#include <utility>

using namespace Picture;
using namespace Picture::Control;
using Titles::kNoLevel;
using Kind = RenderResolution::Kind;

namespace {
struct Quiet {
	Quiet() { LogSetSink([](const char*) {}); }
	~Quiet() { LogSetSink(nullptr); }
};
int  g_looked = 0; // for a library
bool Yes(UpscalerKind) { return ++g_looked > 0; }
bool No(UpscalerKind) { return false; }
StartFacts Mapped() { return {.sizing = {.table = true}, .library_missing = No}; }

Choices With(UpscalerKind up, Preset preset, int level, int output_h = 0) {
	Choices c;
	c.upscaler = up;
	c.preset   = preset;
	c.level    = level;
	c.output_h = output_h;
	return c;
}
constexpr ChangeFacts kTable {.sizing = {.table = true}};
} // namespace

// A preset is a key and a height in the catalog, for the menu, the loader and Decky, and a ratio in the run: they have to be the same size.
PICTURE_TEST(PresetsOfTheCatalogAndOfTheRun) {
	int n = 0;
	for (const auto& p: Catalog::kPresetHeights) {
		const auto preset = PresetOfKey(p.preset);
		CHECK(preset && *preset != Preset::Dynamic && *preset != Preset::Custom);
		CHECK(Titles::LevelSize(Titles::LevelOfPreset(*preset, Titles::kFullLines, {.table = true})).h == static_cast<uint32_t>(p.height));
		n++;
	}
	CHECK(n == 6 && PresetOfKey("dynamic") == Preset::Dynamic && !PresetOfKey("custom") && !PresetOfKey(""));
	CHECK(PresetOfKey("dlaa") == Preset::Dlaa && PresetOfKey("quality") == Preset::Quality && PresetOfKey("ultra_performance") == Preset::UltraPerformance);
}

PICTURE_TEST(StartFactsNobodyFilledIn) {
	const Quiet quiet;
	const auto  s = StartWith({}, {.upscaler = UpscalerKind::HlxFull}, {});
	CHECK(s.choices.upscaler == UpscalerKind::HlxFull && s.stood_in_for == UpscalerKind::Game);
}

PICTURE_TEST(SettingsKeys) {
	CHECK(UpscalerOfKey("hlx_fsr4") == UpscalerKind::Hlx && UpscalerOfKey("hlx_dlss_e") == UpscalerKind::HlxDlss);
	CHECK(UpscalerOfKey("fsr3") == UpscalerKind::Fsr3 && UpscalerOfKey("hlx_fsr4_full") == UpscalerKind::HlxFull);
	CHECK(UpscalerOfKey("game") == UpscalerKind::Game && UpscalerOfKey("auto") == UpscalerKind::Game && UpscalerOfKey("") == UpscalerKind::Game);
	CHECK(FrameGenOfKey("fsr3") == FrameGenMode::Fsr3 && FrameGenOfKey("fsr3_dynamic") == FrameGenMode::Fsr3Dynamic);
	CHECK(FrameGenOfKey("mako") == FrameGenMode::Mako && FrameGenOfKey("mako_dynamic") == FrameGenMode::MakoDynamic);
	CHECK(FrameGenOfKey("on") == FrameGenMode::Off);
	CHECK(PresetOfKey("dynamic") == Preset::Dynamic && PresetOfKey("ultra_performance") == Preset::UltraPerformance && !PresetOfKey("custom"));
	CHECK(std::strcmp(UpscalerName(UpscalerKind::HlxFull), "HLX FSR 4.1.2 Full") == 0 && std::strcmp(FrameGenName(FrameGenMode::Off), "Off") == 0);
	CHECK(IsMako(FrameGenMode::MakoDynamic) && !IsMako(FrameGenMode::Fsr3Dynamic));
	CHECK(FrameGenOfKey("auto") == FrameGenMode::Fsr3);
}

// The keys every Kyty has written into its menu files, whatever number a kind had inside it; and a number is the option's place in its row.
PICTURE_TEST(SettingsKeysOfOldFiles) {
	const std::pair<const char*, UpscalerKind> upscalers[] = {{"game", UpscalerKind::Game}, {"fsr3", UpscalerKind::Fsr3},
	                                                          {"qssr", UpscalerKind::Qssr}, {"hlx_fsr4", UpscalerKind::Hlx},
	                                                          {"hlx_fsr4_full", UpscalerKind::HlxFull}, {"hlx_dlss_e", UpscalerKind::HlxDlss}};
	const std::pair<const char*, FrameGenMode> framegens[] = {{"off", FrameGenMode::Off}, {"fsr3", FrameGenMode::Fsr3}, {"fsr3_dynamic", FrameGenMode::Fsr3Dynamic},
	                                                          {"mako", FrameGenMode::Mako}, {"mako_dynamic", FrameGenMode::MakoDynamic}, {"native_motion", FrameGenMode::NativeMotion}};
	CHECK(std::size(upscalers) == static_cast<size_t>(UpscalerKind::Count) && std::size(framegens) == static_cast<size_t>(FrameGenMode::Count));
	for (const auto& [key, kind]: upscalers) {
		CHECK(UpscalerOfKey(key) == kind && std::strcmp(UpscalerKey(kind), key) == 0 && OptionIndex(RowKey::Upscaler, key) == static_cast<int>(kind));
	}
	for (const auto& [key, mode]: framegens) {
		CHECK(FrameGenOfKey(key) == mode && std::strcmp(FrameGenKey(mode), key) == 0 && OptionIndex(RowKey::FrameGen, key) == static_cast<int>(mode));
	}
	CHECK(UpscalerOfKey("1") == UpscalerKind::Game && FrameGenOfKey("1") == FrameGenMode::Off); // (no file holds a number)
}

PICTURE_TEST(SettingsTarget) {
	const Size k4K {3840, 2160};
	CHECK((TargetSize(With(UpscalerKind::Hlx, Preset::Quality, 15, 1440), k4K) == Size {2560, 1440}));
	CHECK((TargetSize(With(UpscalerKind::Hlx, Preset::Quality, 15, 1800), k4K) == Size {3200, 1800}));
	CHECK(TargetSize(With(UpscalerKind::Hlx, Preset::Dynamic, kNoLevel, 1440), k4K) == k4K); // no fixed size: the game's output
	CHECK(TargetSize(With(UpscalerKind::Game, Preset::Quality, 10, 1440), k4K) == k4K);
	CHECK((TargetSize(With(UpscalerKind::Hlx, Preset::Dlaa, 0, 1440), k4K) == Size {2560, 1440}));
	CHECK(TargetSize(With(UpscalerKind::Hlx, Preset::Quality, 15), k4K) == k4K);
	CHECK((TargetSize(With(UpscalerKind::Hlx, Preset::Quality, 15, 1440), {1920, 1080}) == Size {1920, 1080}));
	// The picture's height goes by the game's own output; what a level is counted from does not.
	for (const int own: {2160, 1440, 1080}) {
		CHECK(TargetLines(With(UpscalerKind::Hlx, Preset::Dynamic, kNoLevel), own) == own && TargetLines(With(UpscalerKind::Game, Preset::Dynamic, kNoLevel, 1440), own) == own);
		CHECK(TargetLines(With(UpscalerKind::Hlx, Preset::Quality, 15, 1440), own) == 1440);
	}
	CHECK(LevelTarget(With(UpscalerKind::Hlx, Preset::Quality, 10)) == 2160 && LevelTarget(With(UpscalerKind::Hlx, Preset::Quality, 15, 1440)) == 1440);
	CHECK(LevelTarget(With(UpscalerKind::Game, Preset::Quality, 10, 1440)) == 2160);
}

PICTURE_TEST(SettingsAreOneValue) {
	Choices all;
	all.upscaler  = UpscalerKind::HlxFull;
	all.preset    = Preset::Custom;
	all.level     = Titles::kLevelLowest;
	all.output_h  = 1800;
	all.sharpness = 10;
	all.framegen  = FrameGenMode::MakoDynamic;
	all.despeckle = 2;
	all.row       = Kind::Fixed;
	all.row_value = 2160;
	PlayerChoices choices {Choices {}};
	CHECK(choices.Now() == Choices {}); // -1s included
	choices.Change([&](Choices& c) { c = all; });
	CHECK(choices.Now() == all && choices.Now().Row() == RenderResolution::Choice({Kind::Fixed, 2160}));

	// Two that change it at once lose nothing, and a reader sees no half of a change.
	choices.Change([](Choices& c) { c.level = c.output_h = c.row_value = 0; });
	std::atomic<bool> torn {false}, stop {false};
	std::thread       reader([&] {
		while (!stop) {
			const auto c = choices.Now();
			if (c.level != c.row_value % 100) torn = true;
		}
	});
	std::thread other([&] {
		for (int i = 0; i < 1000; i++) choices.Change([](Choices& c) { c.output_h++; });
	});
	for (int i = 0; i < 1000; i++) {
		choices.Change([](Choices& c) {
			c.row_value++;
			c.level = c.row_value % 100;
		});
	}
	other.join();
	stop = true;
	reader.join();
	CHECK(choices.Now().output_h == 1000 && choices.Now().row_value == 1000 && !torn);
}

PICTURE_TEST(StartUpscaler) {
	const Quiet quiet;
	auto        s = StartWith({}, {}, Mapped());
	CHECK(s.choices == Choices {} && !s.automatic && !s.framegen_waits && !s.find_best && s.stood_in_for == UpscalerKind::Game);
	s = StartWith({}, {.upscaler = UpscalerKind::HlxFull}, Mapped());
	CHECK(s.choices.upscaler == UpscalerKind::HlxFull && s.stood_in_for == UpscalerKind::Game);
	auto facts            = Mapped();
	facts.library_missing = Yes;
	s                     = StartWith({}, {.upscaler = UpscalerKind::HlxFull}, facts);
	CHECK(s.choices.upscaler == UpscalerKind::Hlx && s.stood_in_for == UpscalerKind::HlxFull);
	s = StartWith({}, {.upscaler = UpscalerKind::Game, .automatic = true, .automatic_upscaler = UpscalerKind::HlxFull}, facts);
	CHECK(s.choices.upscaler == UpscalerKind::Game && s.automatic && s.automatic_upscaler == UpscalerKind::Hlx && s.stood_in_for == UpscalerKind::HlxFull);
	// Files nobody needs are not missed: the automatic upscaler's without automatic, and those of a choice the start does not make.
	s = StartWith({}, {.upscaler = UpscalerKind::HlxDlss, .automatic_upscaler = UpscalerKind::HlxFull}, facts);
	CHECK(s.choices.upscaler == UpscalerKind::HlxDlss && !s.automatic && s.stood_in_for == UpscalerKind::Game);
	CHECK(g_looked == 2); // (and nobody looks for the library of one that has no stand-in: it is its own start that fails)
	s = StartWith(With(UpscalerKind::HlxFull, Preset::Quality, 10), {}, facts);
	CHECK(s.choices.upscaler == UpscalerKind::HlxFull && s.stood_in_for == UpscalerKind::Game);
	s = StartWith({}, {.upscaler = UpscalerKind::HlxDlss, .hlx_by_mode = true}, Mapped());
	CHECK(s.choices.upscaler == UpscalerKind::Hlx);
	s = StartWith(With(UpscalerKind::Fsr3, Preset::Quality, 10), {}, Mapped()); // nothing asked: as it was
	CHECK(s.choices == With(UpscalerKind::Fsr3, Preset::Quality, 10));
}

PICTURE_TEST(StartSize) {
	const Quiet quiet;
	const auto  size = [](const StartChoices& asked, const StartFacts& facts) {
		const auto c = StartWith({}, asked, facts).choices;
		return std::pair {c.level, c.preset};
	};
	const auto is = [](int level, Preset preset) { return std::pair {level, preset}; };
	const StartChoices quality {.upscaler = UpscalerKind::Hlx, .preset = Preset::Quality};
	CHECK(size(quality, Mapped()) == is(10, Preset::Quality));
	auto at_1440     = quality;
	at_1440.output_h = 1440;
	CHECK(size(at_1440, Mapped()) == is(17, Preset::Quality)); // relative to the upscaler's output

	auto row = quality;
	row.row  = "fixed:1080";
	CHECK(size(row, Mapped()) == is(15, Preset::Performance)); // the row goes over the preset
	row.row = "fixed:2160";
	CHECK(size(row, Mapped()) == is(0, Preset::Dlaa));
	row.row = "scale:75";
	auto s  = StartWith({}, row, Mapped());
	CHECK(s.find_best && s.choices.level == kNoLevel && s.choices.preset == Preset::Dynamic && s.choices.row == Kind::Scale && s.choices.row_value == 75);
	row.row = "game";
	CHECK(size(row, Mapped()) == is(kNoLevel, Preset::Dynamic));
	row.row = "nonsense";
	CHECK(size(row, Mapped()) == is(10, Preset::Quality));

	auto level  = quality;
	level.row   = "fixed:1080";
	level.level = 12;
	CHECK(size(level, Mapped()) == is(12, Preset::Balanced));
	level.level = 11;
	CHECK(size(level, Mapped()) == is(11, Preset::Custom));

	const StartFacts written {.sizing = {.at_start = true}, .written_level = 15, .library_missing = No};
	CHECK(size(quality, written) == is(15, Preset::Performance));
	row.row = "fixed:1080"; // (only for a mapped table: elsewhere the row's own backend has done it)
	CHECK(StartWith({}, row, written).choices.row == Kind::Default);
}

PICTURE_TEST(StartWhereNobodySetsTheSize) {
	const Quiet quiet;
	const auto  c = StartWith({}, {.upscaler = UpscalerKind::Fsr3, .output_h = 1440, .preset = Preset::Quality, .level = 12}, {.library_missing = No}).choices;
	CHECK(c.level == kNoLevel && c.preset == Preset::Dynamic && c.upscaler == UpscalerKind::Fsr3);
	CHECK(c.output_h == 1440); // (PSSR's packets bring their own render size; whether they come is not known here)

	// The log says so when a size was asked for, and only then.
	static int ignored = 0;
	LogSetSink([](const char* line) { ignored += std::strstr(line, "preset_ignored") != nullptr ? 1 : 0; });
	StartWith({}, {.upscaler = UpscalerKind::Fsr3}, {.library_missing = No});
	CHECK(ignored == 0);
	StartWith({}, {.preset = Preset::Dlaa}, {.library_missing = No});
	StartWith({}, {.level = 0}, {.library_missing = No});
	CHECK(ignored == 2);
}

PICTURE_TEST(StartFrameGen) {
	const Quiet quiet;
	auto        s = StartWith({}, {.framegen = FrameGenMode::Fsr3}, Mapped());
	CHECK(s.choices.framegen == FrameGenMode::Fsr3 && !s.framegen_waits && s.refused_framegen == FrameGenMode::Off);
	auto dynamic                  = Mapped();
	dynamic.dynamic_framegen_only = true;
	s                             = StartWith({}, {.framegen = FrameGenMode::Fsr3}, dynamic);
	CHECK(s.choices.framegen == FrameGenMode::Fsr3Dynamic && s.refused_framegen == FrameGenMode::Fsr3);
	CHECK(StartWith({}, {.framegen = FrameGenMode::Mako}, dynamic).choices.framegen == FrameGenMode::Mako);
	for (const StartChoices& asked: {StartChoices {.framegen = FrameGenMode::Fsr3, .framegen_when_slow = true},
	                                 StartChoices {.automatic = true, .framegen = FrameGenMode::Fsr3}}) {
		s = StartWith({}, asked, Mapped());
		CHECK(s.choices.framegen == FrameGenMode::Off && s.framegen_waits && s.automatic_framegen == FrameGenMode::Fsr3);
	}
	s = StartWith({}, {.automatic = true, .framegen = FrameGenMode::Mako}, Mapped()); // needs nothing that has to be proven
	CHECK(s.choices.framegen == FrameGenMode::Mako && !s.framegen_waits);
}

PICTURE_TEST(StartLeavesTheRestAlone) {
	const Quiet quiet;
	const auto  asked = StartChoices {.upscaler = UpscalerKind::Hlx, .output_h = 1440, .preset = Preset::Quality, .row = "fixed:1080"};
	auto        c     = Choices {};
	c.sharpness       = 3; // set in the menu while the start was looked up
	c.despeckle       = 2;
	c.framegen        = FrameGenMode::MakoDynamic;
	TakeStart(StartWith({}, asked, Mapped()), &c);
	auto expected      = With(UpscalerKind::Hlx, Preset::UltraQuality, 15, 1440);
	expected.sharpness = 3;
	expected.despeckle = 2;
	expected.framegen  = FrameGenMode::MakoDynamic;
	expected.row       = Kind::Fixed;
	expected.row_value = 1080;
	CHECK(c == expected);
	auto with_framegen     = asked;
	with_framegen.framegen = FrameGenMode::Fsr3;
	TakeStart(StartWith({}, with_framegen, Mapped()), &c);
	CHECK(c.framegen == FrameGenMode::Fsr3);
}

// In the first menus of a title whose profile is only proven later, frame generation is chosen before the start is looked up.
PICTURE_TEST(StartAfterTheFirstChoice) {
	const Quiet quiet;
	auto        now = Choices {};
	for (const auto chosen: {FrameGenMode::Off, FrameGenMode::Mako}) {
		for (const auto asked: {FrameGenMode::MakoDynamic, FrameGenMode::Fsr3}) {
			for (const bool automatic: {false, true}) {
				now.framegen           = chosen;
				auto facts             = Mapped();
				facts.framegen_chosen  = true;
				const auto s           = StartWith(now, {.automatic = automatic, .framegen = asked, .framegen_when_slow = automatic}, facts);
				CHECK(s.choices.framegen == chosen && !s.sets_framegen && !s.framegen_waits);
			}
		}
	}
	AutomaticStart a;
	Start          s;
	s.framegen_waits     = true;
	s.automatic_framegen = FrameGenMode::Fsr3;
	a.FrameGenChosen(); // while the start was looked up
	a.Wait(s, false);
	CHECK(a.TakeFrameGen() == FrameGenMode::Off);
}

PICTURE_TEST(ChangeOfTheUpscaler) {
	const auto now = With(UpscalerKind::Game, Preset::Quality, 10);
	auto       to  = ChangeTo(now, With(UpscalerKind::Hlx, Preset::Quality, 10), kTable);
	CHECK(to.other_upscaler && to.other_images && to.next.level == 10);
	to = ChangeTo(now, With(UpscalerKind::Game, Preset::Performance, 10), kTable);
	CHECK(!to.other_upscaler && !to.other_images && to.next.level == 15); // no upscaler of Kyty's has images
	const auto hlx = With(UpscalerKind::Hlx, Preset::Quality, 10);
	CHECK(!ChangeTo(hlx, hlx, kTable).other_images);
	CHECK(ChangeTo(hlx, With(UpscalerKind::Hlx, Preset::Balanced, 10), kTable).other_images);
	to = ChangeTo(hlx, With(UpscalerKind::Hlx, Preset::Quality, 10, 1440), kTable);
	CHECK(!to.other_upscaler && to.other_images && to.next.level == 17 && to.next.output_h == 1440);
	CHECK(ChangeTo(hlx, With(UpscalerKind::Hlx, Preset::Quality, 10, 1200), kTable).next.output_h == 0);
	CHECK(ChangeTo(hlx, With(UpscalerKind::Hlx, Preset::Custom, 11), kTable).next.level == 11);
	auto written          = kTable;
	written.written_level = 15; // holds until the next start, whatever is chosen
	CHECK(ChangeTo(hlx, With(UpscalerKind::Hlx, Preset::Quality, 10), written).next.level == 15);
	auto sharp      = hlx;
	sharp.sharpness = 7;
	sharp.despeckle = 0;
	CHECK(ChangeTo(sharp, hlx, kTable).next == sharp); // neither is the business of a change like this
}

PICTURE_TEST(ChangeKeepsTheRowsSize) {
	auto now      = With(UpscalerKind::Hlx, Preset::Performance, 15);
	now.row       = Kind::Fixed;
	now.row_value = 1080;
	const auto to = ChangeTo(now, With(UpscalerKind::Hlx, Preset::Performance, 15, 1440), kTable);
	CHECK(to.next.level == 15 && to.next.preset == Preset::UltraQuality); // 1080 lines still, and that ratio's name at 1440
	CHECK(to.other_images && !to.other_upscaler);                         // the output alone is enough for other images
	const auto quality = ChangeTo(now, With(UpscalerKind::Hlx, Preset::Quality, 15), kTable).next; // a preset asked for goes over the row
	CHECK(quality.level == 10 && quality.preset == Preset::Quality);
	CHECK(ChangeTo(now, With(UpscalerKind::Hlx, Preset::Performance, 14, 1440), kTable).next.level == 20); // the menu set a size itself
	now.row       = Kind::Scale;
	now.row_value = 75;
	CHECK(ChangeTo(now, With(UpscalerKind::Hlx, Preset::Performance, 15, 1440), kTable).next.level == 20); // a share of a best not known yet
	auto best       = kTable;
	best.best_level = 10; // 1440 lines, and 75 % of it
	CHECK(ChangeTo(now, With(UpscalerKind::Hlx, Preset::Performance, 15), best).next.level == 15);
	CHECK(ChangeTo(now, With(UpscalerKind::Hlx, Preset::Performance, 15, 1440), best).next.level == 15); // 1080 lines still
	auto uncapped       = now;
	uncapped.level      = 8; // 75 % of 4K, on the table 1584 lines
	uncapped.preset     = Preset::Custom;
	auto best_is_4k     = kTable;
	best_is_4k.best_level = 0;
	CHECK(ChangeTo(uncapped, With(UpscalerKind::Hlx, Preset::Custom, 8, 1440), best_is_4k).next.level == 10); // nothing above the output
	auto of_game = now;
	of_game.row  = Kind::Game;
	CHECK(ChangeTo(of_game, With(UpscalerKind::Hlx, Preset::Performance, 15, 1440), best).next.level == 20); // the row names no size
	CHECK(ChangeTo(now, With(UpscalerKind::Hlx, Preset::Performance, 15), {.sizing = {.at_start = true}, .best_level = 0}).next.level == 15);
}

PICTURE_TEST(ChangeOfTheRow) {
	const auto now = With(UpscalerKind::Hlx, Preset::Quality, 10, 1440);
	auto       s   = WithRow(now, {Kind::Fixed, 1080}, kTable);
	CHECK(s.level == 15 && s.preset == Preset::UltraQuality && s.upscaler == UpscalerKind::Hlx && s.output_h == 1440);
	CHECK(WithRow(now, {Kind::Fixed, 1800}, kTable).level == 10); // nothing above the upscaler's output
	s = WithRow(now, {Kind::Game, 0}, kTable);
	CHECK(s.level == kNoLevel && s.preset == Preset::Dynamic);

	auto scaled      = With(UpscalerKind::Game, Preset::Dynamic, kNoLevel);
	scaled.row       = Kind::Scale;
	scaled.row_value = 75;
	auto best        = kTable;
	CHECK(!AtBestLevel(scaled, best)); // not known
	best.best_level = 0;
	const auto at   = AtBestLevel(scaled, best);
	CHECK(at && at->level == 8 && at->preset == Preset::Custom); // 1620 lines asked: 1584 is the next below
	scaled.level = 8;
	CHECK(!AtBestLevel(scaled, best)); // there already
	scaled.row = Kind::Fixed;
	CHECK(!AtBestLevel(scaled, best));
}

// ---- What starts by itself ----
namespace {
std::atomic<int> g_frames {0};
double           g_time = 0, g_rate = 0;
AutomaticStart*  g_choose = nullptr; // the player makes a choice in this one
int              g_choose_at = 0;     // while it sleeps for the n-th time
double           Time() { return g_time; }
void             Sleep(int seconds) {
	g_time += seconds;
	g_frames += static_cast<int>(g_rate * seconds);
	if (g_choose != nullptr && --g_choose_at == 0) g_choose->FrameGenChosen();
}
constexpr AutomaticStart::Time kScripted {.now = Time, .sleep = Sleep};
} // namespace

PICTURE_TEST(AutomaticStartIsOnce) {
	AutomaticStart a;
	CHECK(!a.TakeUpscaler() && a.TakeFrameGen() == FrameGenMode::Off && !a.FrameGenWhenSlow());
	Start s;
	s.automatic          = true;
	s.automatic_upscaler = UpscalerKind::HlxDlss;
	s.framegen_waits     = true;
	s.automatic_framegen = FrameGenMode::Fsr3;
	a.Wait(s, true);
	CHECK(a.FrameGenWhenSlow() && a.TakeUpscaler() == UpscalerKind::HlxDlss && !a.TakeUpscaler());
	CHECK(a.TakeFrameGen() == FrameGenMode::Fsr3 && a.TakeFrameGen() == FrameGenMode::Off);
	a.Wait(s, false);
	a.UpscalerChosen();
	a.FrameGenChosen();
	CHECK(!a.TakeUpscaler() && a.TakeFrameGen() == FrameGenMode::Off);
}

PICTURE_TEST(AutomaticStartWhenSlow) {
	const Quiet    quiet;
	AutomaticStart a;
	g_rate = 49;
	g_time = 0;
	CHECK(a.WaitUntilSlow(g_frames, kScripted) == 49.0 && g_time == 25); // the settling, and one window
	for (const double keeps_up: {50.0, 60.0, 1.0, 0.0}) { // (0 and 1: a loading screen, not a slow game)
		g_rate = keeps_up;
		g_time = 0;
		g_choose    = &a;
		g_choose_at = 50;
		CHECK(!a.WaitUntilSlow(g_frames, kScripted) && g_choose_at == 0);
	}
	g_rate   = 30;
	g_choose_at = 2; // in the window that shows it is slow
	CHECK(!a.WaitUntilSlow(g_frames, kScripted));
	g_choose = nullptr;
}
