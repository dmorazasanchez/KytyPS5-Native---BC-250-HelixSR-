#include "graphics/picture/control/statusLine.h"
#include "graphics/picture/control/upscalerStatus.h"
#include "picture/check.h"

#include <algorithm>
#include <cstdio>
#include <string>

using namespace Picture::Control;

PICTURE_TEST(StatusLineAHeightWithoutThePs5sHasNoShare) {
	TitleCaps     c;
	ImageSettings s;
	s.render_h = 1080;
	CHECK(StatusLine(Resolve(c, s, {}, {}), c, s, {}).starts_with("Renders 1080p \xe2\x86\x92"));
	c.ps5_h = 1440;
	CHECK(StatusLine(Resolve(c, s, {}, {}), c, s, {}).starts_with("Renders 1080p (75 %) \xe2\x86\x92"));
}

// The height in the line is the one that is written, whatever was asked for (G235: 2160p was said of a picture of 2560x1440).
PICTURE_TEST(StatusLineSaysTheHeightThatIsMade) {
	TitleCaps c;
	c.profile       = true;
	c.ps5_h         = 1440;
	c.outputs_kyty  = {1800, 1440};
	ImageSettings s;
	s.upscaler = UpscalerKind::Fsr3;
	s.render_h = 1440;
	s.output   = 1440;
	auto       plan = Resolve(c, s, {}, {});
	const auto now  = [&](const OutputFacts& f) { return OutputNow(plan, s, f); };
	CHECK(now({.made = 1440}) == 1440 && now({.made = 1440, .unused = true}) == 1440);
	plan.output_h = now({.made = 1440});
	CHECK(StatusLine(plan, c, s, {}).starts_with("Renders 1440p (PS5) \xe2\x86\x92 FSR 3.1.4 (Kyty) \xe2\x86\x92 1440p"));
	// Before its first picture, or with another in its place, by what is known.
	CHECK(now({}) == 1440 && now({.unused = true}) == 2160 && now({.stands_in = true, .made = 1440}) == 2160);
	CHECK(now({.engine_writes = true, .unused = true}) == 1440);
	s.render_h = 1656; // (an upscaler makes no picture smaller)
	CHECK(now({}) == 2160 && now({.made = 2160}) == 2160);
	s.upscaler = UpscalerKind::Game;
	s.output   = 0;
	plan       = Resolve(c, s, {}, {});
	CHECK(now({.screen_1080 = true}) == 1080 && now({.made = 1440}) == 2160); // (Kyty's last picture is no longer shown)
}

PICTURE_TEST(StatusLineMemoryOfNothing) {
	const TitleCaps c;
	CHECK(MemoryLine(Resolve(c, {}, {}, {500}), nullptr).find("Kyty adds nothing") != std::string::npos);
	CHECK(MemoryLine(Resolve(c, {}, {}, {}), nullptr).empty()); // (no known budget)
}

// Each of the two lines above the menu's rows is one line, whatever is chosen: a second one moves all rows down (G241).
PICTURE_TEST(StatusLineHeaderIsOneLine) {
	const auto width = [](const std::string& s) { return std::count_if(s.begin(), s.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xc0u) != 0x80u; }); };
	TitleCaps  c;
	c.profile = c.pssr_path = true;
	c.ps5_h                 = 2160;
	c.outputs_kyty          = {1800, 1440};
	c.backend               = Backend::Step; // "up to"
	std::string longest;
	for (int u = 0; u < static_cast<int>(UpscalerKind::Count); u++) {
		for (const FrameGenMode fg: {FrameGenMode::Off, FrameGenMode::Fsr3, FrameGenMode::Fsr3Dynamic, FrameGenMode::Mako, FrameGenMode::MakoDynamic, FrameGenMode::NativeMotion}) {
			for (const Source from: {Source::Standard, Source::Pssr}) {
				ImageSettings s;
				s.upscaler = static_cast<UpscalerKind>(u);
				s.framegen = fg;
				s.source   = from;
				s.render_h = 1440;
				Plan now   = Resolve(c, s, {}, {});
				if (const std::string line = HeaderLine(now, c, s); width(line) > width(longest)) longest = line;
				CHECK(HeaderLine(now, c, s).find("cap") == std::string::npos);
				// Four figures each, a part that is not measured, and a staged choice.
				now.budget_mib = 9999, now.kyty_mib = 1111, now.mib_partial = true;
				Plan staged     = now;
				staged.kyty_mib = 1234;
				CHECK(width(MemoryLine(now, &staged)) <= kHeaderChars);
				staged.kyty_mib = 19999;
				CHECK(width(MemoryLine(now, &staged)) <= kHeaderChars);
			}
		}
	}
	if (width(longest) > kHeaderChars) std::printf("%s: %d\n", longest.c_str(), static_cast<int>(width(longest)));
	CHECK(width(longest) <= kHeaderChars && longest.find("dynamic") != std::string::npos);
	ImageSettings s;
	s.framegen = FrameGenMode::Fsr3;
	CHECK(HeaderLine(Resolve(c, s, {}, {}), c, s).ends_with("FG 2x"));
	s.framegen = FrameGenMode::Off;
	CHECK(HeaderLine(Resolve(c, s, {}, {}), c, s).ends_with("FG off"));
}

// An upscaler or a frame generation that waits for memory: the line of what runs, and each of the lines that say what waits.
PICTURE_TEST(StatusLineHeaderIsOneLineWhileItWaits) {
	const auto width = [](const std::string& s) { return std::count_if(s.begin(), s.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xc0u) != 0x80u; }); };
	TitleCaps  c;
	c.profile = c.pssr_path = true;
	c.ps5_h                 = 2160;
	c.backend               = Backend::Step; // "up to"
	for (int u = 1; u < static_cast<int>(UpscalerKind::Count); u++) {
		for (int fg = 0; fg < static_cast<int>(FrameGenMode::Count); fg++) {
			for (const Source from: {Source::Standard, Source::Pssr}) {
				const ImageSettings s {.render_h = 1440, .upscaler = static_cast<UpscalerKind>(u), .source = from, .framegen = static_cast<FrameGenMode>(fg)};
				for (const char* instead: {UpscalerName(UpscalerKind::Game), kPlainScaling}) {
					Plan now      = Resolve(c, s, {}, {});
					now.fallbacks = {{"upscaler", UpscalerName(s.upscaler), instead, kWaitsForMemory, "kyty", true}};
					if (s.framegen != FrameGenMode::Off) now.fallbacks.push_back({"framegen_pause", FrameGenName(s.framegen), "paused", kWaitsForMemory, "kyty", true});
					const auto lines = FallbackLines(now.fallbacks);
					CHECK(lines.size() == now.fallbacks.size() && HeaderLine(now, c, s).find(instead) != std::string::npos);
					CHECK(width(HeaderLine(now, c, s)) <= kHeaderChars);
					for (const auto& line: lines) CHECK(width(line) <= kHeaderChars);
				}
			}
		}
	}
}

PICTURE_TEST(StatusLineMemorySaysNowAndThen) {
	Plan now;
	now.budget_mib = 2799, now.kyty_mib = 1106;
	Plan staged     = now;
	staged.kyty_mib = 1559;
	CHECK(MemoryLine(now, nullptr).ends_with("Kyty 1106 MB \xc2\xb7 1693 MB left") && MemoryLine(now, &now) == MemoryLine(now, nullptr));
	CHECK(MemoryLine(now, &staged).ends_with("1693 MB left \xe2\x86\x92 1240 MB left"));
	staged.kyty_mib = 3000;
	CHECK(MemoryLine(now, &staged).ends_with("\xe2\x86\x92 201 MB too much"));
}

PICTURE_TEST(OptionRowsEveryWhenHasItsOwnWords) {
	const std::string live = WhenText(When::Live), apply = WhenText(When::Apply), next = WhenText(When::NextStart);
	CHECK(!live.empty() && !apply.empty() && !next.empty() && live != apply && apply != next && live != next);
}
