// VRR vblank timing (graphics/presentation/vrr.h) and the flips of direct presentation (window/flipPacer.h, standingLine.h), driven through a simulated title
// and display.
#include "graphics/presentation/displayVblank.h"
#include "graphics/presentation/vblankStamp.h"
#include "graphics/presentation/vrr.h"
#include "graphics/presentation/window/flipPacer.h"
#include "graphics/presentation/window/standingLine.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <vector>

#if defined(__linux__)
#include <cstdarg>
#include <cstdint>
#include <cstring>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace {

namespace Vrr = Libs::VideoOut::Vrr;

constexpr double INF = std::numeric_limits<double>::infinity();

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "VideoOutVrrTests: failed: %s\n", message);
		std::abort();
	}
}

bool Near(double a, double b) {
	return std::fabs(a - b) < 1e-9;
}

void TestTitleVblankHz() {
	// A 120 Hz output: 120 vblanks a second only for a title that asked for a high-rate mode.
	Check(Vrr::TicksPerVblank(120, 60) == 2 && Vrr::TicksPerVblank(119, 60) == 2, "the TV's port has every second vblank of a headset's");
	Check(Vrr::TicksPerVblank(120, 120) == 1 && Vrr::TicksPerVblank(60, 60) == 1 && Vrr::TicksPerVblank(60, 120) == 1, "ports of one rate have them all");
	Check(Vrr::TitleVblankHz(120, false, false) == 60, "120 Hz output, title did not ask: 60");
	Check(Vrr::TitleVblankHz(120, true, false) == 120, "120 Hz output, title asked: 120");
	Check(Vrr::TitleVblankHz(119, false, false) == 60, "119 counts as a high rate");
	Check(Vrr::TitleVblankHz(144, false, false) == 60, "above 120 too");
	Check(Vrr::TitleVblankHz(144, true, false) == 144, "the configured rate when asked");
	// KYTY_VBLANK_HIGH_RATE=always: as configured.
	Check(Vrr::TitleVblankHz(120, false, true) == 120, "always: the configured rate");
	// Rates below 119 are given as they are.
	Check(Vrr::TitleVblankHz(60, false, false) == 60, "60 stays");
	Check(Vrr::TitleVblankHz(60, true, false) == 60, "60 stays when the title asks for 120");
	Check(Vrr::TitleVblankHz(90, false, false) == 90, "90 stays");
	Check(Vrr::TitleVblankHz(30, false, false) == 30, "30 stays");
	// Without a configured rate the output follows the display: 120 on a display of 119 Hz or more, else 60.
	Check(Vrr::OutputHz(60, true, 120) == 120, "auto: a 120 Hz display gives a 120 Hz output");
	Check(Vrr::OutputHz(60, true, 144) == 120, "auto: a 144 Hz display gives a 120 Hz output");
	Check(Vrr::OutputHz(60, true, 119) == 120, "auto: 119 counts");
	Check(Vrr::OutputHz(60, true, 90) == 60, "auto: a 90 Hz display gives a 60 Hz output");
	Check(Vrr::OutputHz(60, true, 60) == 60, "auto: a 60 Hz display");
	Check(Vrr::OutputHz(60, true, 0) == 60, "auto: display not known");
	Check(Vrr::OutputHz(120, true, 60) == 60, "auto ignores the configured number");
	Check(Vrr::OutputHz(90, false, 120) == 90, "a configured rate wins over the display");
	Check(Vrr::OutputHz(60, false, 120) == 60, "configured 60 on a 120 Hz display stays 60");
	// Which display: gamescope's report, else the window system's (a desktop); 59.94 and 119.88 are what they are sold as.
	Check(Vrr::KnownHz(120, 60.0f) == 120 && Vrr::KnownHz(60, 143.9f) == 60, "gamescope's report goes first");
	Check(Vrr::KnownHz(0, 59.94f) == 60 && Vrr::KnownHz(0, 119.88f) == 120 && Vrr::KnownHz(0, 143.97f) == 144, "the window's display without it");
	Check(Vrr::KnownHz(0, 0.0f) == 0, "neither");
	Check(Vrr::OutputHz(60, true, Vrr::KnownHz(0, 119.88f)) == 120 && Vrr::OutputHz(60, true, Vrr::KnownHz(0, 59.94f)) == 60, "a desktop's 120 Hz screen offers the 120 Hz output, a 60 Hz one does not");
	// Together: a 120 Hz display, nothing configured, a title that did not ask gets 60, one that asked 120.
	Check(Vrr::TitleVblankHz(Vrr::OutputHz(60, true, 120), false, false) == 60, "auto, title did not ask");
	Check(Vrr::TitleVblankHz(Vrr::OutputHz(60, true, 120), true, false) == 120, "auto, title asked");
	// KYTY_VBLANK_HIGH_RATE=always only with a rate set by hand: with the display's 120 Hz a title that did not ask
	// still gets 60 (bc250-emulators #11), with 120 set by hand it gets 120 as before.
	Check(!Vrr::HighRateAlwaysApplies(true, true), "always does nothing with the display's rate");
	Check(Vrr::HighRateAlwaysApplies(true, false), "always applies to a rate set by hand");
	Check(!Vrr::HighRateAlwaysApplies(false, false), "not set: no");
	Check(Vrr::TitleVblankHz(Vrr::OutputHz(60, true, 120), false, Vrr::HighRateAlwaysApplies(true, true)) == 60,
	      "auto + always, title did not ask: 60");
	Check(Vrr::TitleVblankHz(Vrr::OutputHz(120, false, 120), false, Vrr::HighRateAlwaysApplies(true, false)) == 120,
	      "120 set by hand + always: 120");
	// A title capped at 30 (flip rate 1) on a 120 Hz output it did not ask for stays at 30, not 60.
	const auto t = Vrr::MakeTiming(Vrr::TitleVblankHz(120, false, false), 120);
	Check(Near(Vrr::FlipDue(0.0, 1, t), 2.0 / 60.0), "flip rate 1 is 30 a second without the high rate");
	Check(Near(Vrr::FlipDue(0.0, 0, t), 1.0 / 60.0), "flip rate 0 is 60 a second without the high rate");
}

void TestStamps() {
	namespace Stamp    = Libs::VideoOut::Stamp;
	constexpr double p = 1.0 / 60;
	Check(Stamp::Vblank(1.0, 1.00005, p) == 1.0 && Stamp::Vblank(1.0, 1.0 + 0.9 * p, p) == 1.0, "a vblank carries its due time");
	Check(Stamp::Vblank(1.0, 1.0 + 1.1 * p, p) == 1.0 + 1.1 * p, "one a period behind carries the time it comes");
	Check(Stamp::Vblank(1.0, 0.999, p) == 0.999, "never a time to come");
	Check(Stamp::Flip(1.0, 0.98, 1.002) == 1.0 && Stamp::Flip(1.0, 1.001, 1.002) == 1.001 && Stamp::Flip(1.0, 1.005, 1.002) == 1.002, "a flip carries its vblank's, or its frame's");
	Stamp::Lateness late;
	Check(late.Take().n == 0, "nothing");
	for (int i = 1; i <= 100; i++) late.Add(i * 1e-6);
	const auto s = late.Take();
	Check(s.n == 100 && std::fabs(s.mean - 50.5e-6) < 1e-9 && std::fabs(s.p99 - 99e-6) < 1e-9 && std::fabs(s.max - 100e-6) < 1e-9, "mean, 99th and maximum");
	late.Add(-1.0);
	Check(late.Take().max == 0, "early is not late");
	for (size_t i = 0; i < Stamp::Lateness::kMost + 5; i++) late.Add(1e-3);
	Check(late.Full() && late.Take().n == Stamp::Lateness::kMost && !late.Full(), "no more than there is room for");
}

void TestRefreshes() {
	// The refreshes of the display that a vblank of the title's lasts.
	Check(Vrr::RefreshesPerVblank(60, 60) == 1 && Vrr::RefreshesPerVblank(120, 120) == 1, "the same rate");
	Check(Vrr::RefreshesPerVblank(60, 120) == 2 && Vrr::RefreshesPerVblank(60, 119) == 2 && Vrr::RefreshesPerVblank(60, 240) == 4, "a faster display");
	Check(Vrr::RefreshesPerVblank(30, 60) == 2 && Vrr::RefreshesPerVblank(40, 120) == 3, "a vblank rate set by hand");
	Check(Vrr::RefreshesPerVblank(60, 90) == 1 && Vrr::RefreshesPerVblank(60, 144) == 1 && Vrr::RefreshesPerVblank(60, 100) == 1, "no multiple");
	Check(Vrr::RefreshesPerVblank(120, 60) == 1 && Vrr::RefreshesPerVblank(60, 0) == 1 && Vrr::RefreshesPerVblank(0, 60) == 1, "a slower display, or not known");
	// gamescope's frame limit: how many pictures a second it lets through.
	Check(Vrr::PictureHz(120, 0, true) == 120 && Vrr::PictureHz(120, 0, false) == 120 && Vrr::PictureHz(0, 60, true) == 0, "no limit, no display");
	Check(Vrr::PictureHz(120, 60, true) == 60 && Vrr::PictureHz(120, 119, true) == 120 && Vrr::PictureHz(120, 118, true) == 118 && Vrr::PictureHz(120, 144, true) == 120, "with VRR");
	Check(Vrr::PictureHz(120, 60, false) == 60 && Vrr::PictureHz(120, 50, false) == 60 && Vrr::PictureHz(144, 60, false) == 72 && Vrr::PictureHz(90, 60, false) == 90 &&
	          Vrr::PictureHz(165, 60, false) == 82.5 && Vrr::PictureHz(60, 60, false) == 60,
	      "whole refreshes at a fixed rate");
	Check(Vrr::RefreshesPerVblank(60, Vrr::PictureHz(120, 60, false)) == 1 && Vrr::RefreshesPerVblank(60, 82.5) == 1 && Vrr::RefreshesPerVblank(60, 119.88) == 2, "a vblank of a limited one");
	Check(Near(Vrr::MakeTiming(60, 40).min_frame, 0.025), "the shortest frame");
	// How long before the display's vblank a tick comes.
	namespace Display = Libs::VideoOut::DisplayVblank;
	const double p = 1.0 / 120;
	Check(Near(Display::Before(10.0, 1.0 / 60, {10.002, p}), 0.002) && Near(Display::Before(10.0, 1.0 / 60, {10.002 - 7 * p, p}), 0.002), "from any of its vblanks");
	Check(Near(Display::Before(10.0, 1.0 / 60, {9.999, p}), p - 0.001), "the next one");
	Check(Display::Before(10.0, 1.0 / 60, {10.002, 1.0 / 90}) == 0 && Display::Before(10.0, 1.0 / 60, {10.002, 0.0158}) == 0, "another rate, or one that varies: not known");
	Check(Display::Before(10.0, 1.0 / 60, {10.002, 1.001 / 60}) > 0, "59.94 is near enough");
	// A display that the title's vblanks do not follow.
	const auto beside = Display::BesideOf(10.0, 1.0 / 60, {9.999, 1.0 / 144}, 144);
	Check(Near(beside.refreshes, 2.4) && Near(beside.lead, 1.0 / 144 - 0.001), "its refreshes, and the next one");
	const auto none = [](double period, double hz) { return Display::BesideOf(10.0, 1.0 / 60, {10.002, period}, hz).refreshes == 0; };
	Check(none(1.0 / 120, 120) && none(1.0 / 60, 60) && none(1.001 / 60, 60) && none(1.0 / 50, 50), "one that they follow, and a slower one");
	Check(none(1.0 / 144, 72) && none(1.0 / 144, 0) && none(0, 144), "a frame limit, or another rate than the display is said to have");
}

void TestFlipDue() {
	const auto t = Vrr::MakeTiming(60, 0);
	// Rate 0: one period after the last flip; rate 1 (a title capped at 30): two.
	Check(Near(Vrr::FlipDue(1.0, 0, t), 1.0 + 1.0 / 60.0), "rate 0 waits one period");
	Check(Near(Vrr::FlipDue(1.0, 1, t), 1.0 + 2.0 / 60.0), "rate 1 waits two periods");
	Check(Near(Vrr::FlipDue(1.0, 2, t), 1.0 + 3.0 / 60.0), "rate 2 waits three periods");
	auto forty = t;
	forty.cap  = Vrr::CAP_40_FRAME;
	Check(Near(Vrr::FlipDue(1.0, 0, forty), 1.025) && Near(Vrr::FlipDue(1.0, 1, forty), 1.0 + 2.0 / 60.0), "40 a second by time");
	Check(Vrr::Takes40(true, 120) && Vrr::Takes40(true, 144) && !Vrr::Takes40(false, 120) && !Vrr::Takes40(true, 60) && !Vrr::Takes40(true, 0), "who takes 40");
	for (const int cap: {-1, 0, 1, 2}) Check(Vrr::FlipRateOfCap(cap, 60, true) == cap, "the others count vblanks");
	Check(Vrr::FlipRateOfCap(Vrr::CAP_40, 60, true) == 0 && Vrr::FlipRateOfCap(Vrr::CAP_40, 60, false) == 1 && Vrr::FlipRateOfCap(Vrr::CAP_40, 59, false) == 1, "60 vblanks");
	Check(Vrr::FlipRateOfCap(Vrr::CAP_40, 120, true) == 2 && Vrr::FlipRateOfCap(Vrr::CAP_40, 119, false) == 2 && Vrr::FlipRateOfCap(Vrr::CAP_40, 90, false) == 2, "more vblanks");
	// The display's highest refresh bounds it too: a 120 Hz output on a 60 Hz display flips at 60.
	const auto fast = Vrr::MakeTiming(120, 60);
	Check(Near(Vrr::FlipDue(0.0, 0, fast), 1.0 / 60.0), "display refresh bounds the flip");
	Check(Near(Vrr::FlipDue(0.0, 1, fast), 2.0 / 120.0), "flip rate on a faster output");
}

void TestNextVblank() {
	const auto t = Vrr::MakeTiming(60, 60);
	// Nothing to show: one period, as at a fixed rate; a pending flip holds it to the lowest refresh.
	Check(Near(Vrr::NextVblank(0.0, INF, false, t), 1.0 / 60.0), "idle vblank after one period");
	Check(Near(Vrr::NextVblank(0.0, INF, true, t), 1.0 / Vrr::MIN_REFRESH_HZ), "pending flip holds to 48 Hz");
	// A ready flip due 12 ms after the last vblank comes then, not at 16.7 ms.
	Check(Near(Vrr::NextVblank(0.0, 0.012, true, t), 0.012), "flip shown when due");
	// Never two vblanks closer than the minimum gap.
	Check(Near(Vrr::NextVblank(0.0, 0.0, true, t), Vrr::MIN_VBLANK_GAP), "minimum gap between vblanks");
	// A flip due later than the idle vblank waits for the vblank after.
	Check(Near(Vrr::NextVblank(0.0, 0.030, false, t), 1.0 / 60.0), "late due flip after an idle vblank");
}

// A title that flips every `frame` seconds (its frame is done `frame` after the previous one was shown,
// or after it was done when that is later), at flip rate `rate`. Returns the times its flips are shown.
std::vector<double> Simulate(double frame, int rate, const Vrr::Timing& t, double seconds, size_t* vblanks) {
	std::vector<double> shown;
	double              last_vblank = 0;
	double              last_flip   = -1.0;
	double              done        = frame;
	*vblanks                        = 0;
	while (last_vblank < seconds) {
		const double due  = std::max(done, Vrr::FlipDue(last_flip, rate, t));
		const double next = Vrr::NextVblank(last_vblank, due, true, t);
		last_vblank       = next;
		(*vblanks)++;
		if (next + 1e-12 >= due) {
			shown.push_back(next);
			last_flip = next;
			done      = std::max(done, next) + frame;
		}
	}
	return shown;
}

void TestTitles() {
	const auto t       = Vrr::MakeTiming(60, 60);
	size_t     vblanks = 0;
	// A title that takes 28 ms a frame: every frame 28 ms apart, where a fixed 60 Hz vblank shows
	// them 33.3 ms apart.
	auto shown = Simulate(0.028, 0, t, 10.0, &vblanks);
	for (size_t i = 1; i < shown.size(); i++) {
		Check(Near(shown[i] - shown[i - 1], 0.028), "28 ms frames shown 28 ms apart");
	}
	// Capped at 30 by its flip rate, a title faster than that still flips at 30.
	shown = Simulate(0.010, 1, t, 10.0, &vblanks);
	for (size_t i = 1; i < shown.size(); i++) {
		Check(Near(shown[i] - shown[i - 1], 2.0 / 60.0), "rate 1 stays at 30 Hz");
	}
	Check(vblanks <= static_cast<size_t>(10.0 * 60.0) + 2, "a 30 Hz title sees at most 60 vblanks a second");
	// At rate 0 a title faster than the output stays at the output's rate.
	shown = Simulate(0.005, 0, t, 10.0, &vblanks);
	for (size_t i = 1; i < shown.size(); i++) {
		Check(Near(shown[i] - shown[i - 1], 1.0 / 60.0), "rate 0 stays at 60 Hz");
	}
	// A late 36 ms frame of a title capped at 30 is shown at 36 ms, not at the 50 ms vblank.
	shown = Simulate(0.036, 1, t, 10.0, &vblanks);
	for (size_t i = 1; i < shown.size(); i++) {
		Check(Near(shown[i] - shown[i - 1], 0.036), "36 ms frames shown 36 ms apart");
	}
}

// The fixed-rate timer's lead to the display's vblank (graphics/presentation/displayVblank.h).
void TestDisplayVblank() {
	namespace Dv = Libs::VideoOut::DisplayVblank;
	const double p60 = 1.0 / 60.0;
	Check(Near(Dv::Grid(p60, p60), p60), "a 60 Hz output follows a 60 Hz display");
	Check(Near(Dv::Grid(p60, 1.0 / 59.94), 1.0 / 59.94), "and one a little slower");
	Check(Near(Dv::Grid(p60, 1.0 / 120.0), 1.0 / 120.0), "a 60 Hz output on a 120 Hz display ticks at every second vblank");
	Check(Near(Dv::Grid(1.0 / 120.0, p60), p60 / 2.0), "a 120 Hz output on a 60 Hz display ticks twice a refresh");
	Check(Dv::Grid(p60, 1.0 / 50.0) == 0 && Dv::Grid(p60, 1.0 / 144.0) == 0, "an output the display's rate does not divide is left alone");
	Check(Dv::Grid(p60, 0) == 0, "no display period, no grid");

	// A timer with its own phase reaches the lead and stays there, a step of at most half a millisecond at a time.
	const Dv::Reading display {100.0, 1.0 / 59.95};
	const double      lead = 0.006;
	double            tick = 100.0 + 0.0129; // 4 ms short of the lead
	double            worst = 0;
	for (int i = 0; i < 120; i++) {
		const double step = Dv::Correction(tick, p60, display, lead, 0.0005);
		worst             = std::max(worst, std::fabs(step));
		tick += p60 + step;
	}
	const double phase = std::remainder(tick - (display.vblank - lead), display.period);
	Check(worst <= 0.0005 + 1e-12, "the vblanks never jump");
	Check(std::fabs(phase) < 50e-6, "the ticks keep the lead, following the display's rate");
	Check(Dv::Correction(tick, p60, Dv::Reading {100.0, 1.0 / 50.0}, lead, 0.0005) == 0, "no correction without a grid");
}

} // namespace

// What the title is told, tick by tick, as the fixed-rate loop of VideoOut makes them, beside a display that loses its timing, comes back with another
// phase, changes its mode and has VRR for a while.
struct Display {
	double vblank = 0, period = 0; // 0: nothing to read
	bool   varies = false;
	uint32_t hz   = 60;
};
std::vector<double> Ticks(const Display& (*at)(double), double seconds, bool follow) {
	namespace Dv = Libs::VideoOut::DisplayVblank;
	const double        period = 1.0 / 60;
	std::vector<double> ticks;
	double              now = 1000.0123;
	unsigned            noise = 1;
	while (now < 1000.0 + seconds) {
		noise = noise * 1103515245u + 12345u;
		now += static_cast<double>(noise >> 16u & 0x3fu) * 1e-6; // (a wait ends a little late, 0 to 63 us)
		ticks.push_back(now);
		const Display& d = at(now);
		Dv::Reading    reading {d.vblank + std::floor((now - d.vblank) / (d.period > 0 ? d.period : 1)) * d.period, d.period};
		now += period + (follow ? Dv::Step(now, period, d.period > 0 ? &reading : nullptr, d.varies, d.hz, Dv::kLead) : 0);
	}
	return ticks;
}
void TestTitleSeesTheDisplaysRate() {
	namespace Dv = Libs::VideoOut::DisplayVblank;
	static const Display tv {990.0, 1.001 / 60};
	const auto           free = Ticks([](double) -> const Display& { return tv; }, 120, false), led = Ticks([](double) -> const Display& { return tv; }, 120, true);
	// (the first second: the way to the display's vblank)
	const auto rate = [](const std::vector<double>& t) { return static_cast<double>(t.size() - 61) / (t.back() - t[60]); };
	Check(std::fabs(rate(led) - 60 / 1.001) < 0.002, "a title on a 59.94 Hz display gets 59.94 vblanks a second");
	Check(rate(free) > 59.85 && rate(free) <= 60.0, "60 less its own lateness with the timer free");
	for (size_t i = 1; i < led.size(); i++) {
		Check(std::fabs(led[i] - led[i - 1] - 1.0 / 60) < Dv::kMostStep + 7e-5, "no vblank is longer or shorter by more than the limit");
		if (i > 60) Check(std::fabs(led[i] - led[i - 1] - 1.001 / 60) < 1.2e-4, "and once it follows none by more than its lateness");
		if (i > 60) Check(std::fabs(Dv::Before(led[i], 1.0 / 60, {tv.vblank, tv.period}) - Dv::kLead) < 1.5e-4, "all of them as long before the display's");
	}
}
void TestDisplayThatChanges() {
	namespace Dv = Libs::VideoOut::DisplayVblank;
	static const Display before {990.0, 1.001 / 60}, gone {}, back {990.0053, 1.001 / 60}, fast {990.0011, 1.001 / 120, false, 120}, other {990.0, 1.0 / 50, false, 50},
	    vrr {990.0, 1.0 / 60.2, true, 120}, average {990.0, 1.0 / 63.2, false, 120};
	const auto at = [](double t) -> const Display& { // the display is lost (standby), comes back; 120 Hz; 50 Hz; VRR; another average than its rate; and again
		const double s = t - 1000;
		return s < 10 ? before : s < 14 ? gone : s < 24 ? back : s < 34 ? fast : s < 39 ? other : s < 44 ? vrr : s < 49 ? average : before;
	};
	const auto ticks = Ticks(at, 60, true);
	for (size_t i = 1; i < ticks.size(); i++) {
		const double s = ticks[i - 1] - 1000, off = std::fabs(ticks[i] - ticks[i - 1] - 1.0 / 60);
		Check(off < Dv::kMostStep + 7e-5, "no jump, whatever the display does");
		const bool alone = (s > 10 && s < 14) || (s > 34 && s < 49);
		if (alone) Check(off < 7e-5, "nothing to follow: a timer as before, with VRR too");
		const double e = ticks[i] - 1000;
		if ((s > 15 && e < 24) || (s > 25 && e < 34) || s > 50) {
			const Display& d = at(ticks[i]);
			Check(std::fabs(Dv::Before(ticks[i], 1.0 / 60, {d.vblank, d.period}) - Dv::kLead) < 1.5e-4, "a second later it follows again");
		}
	}
	// The switches.
	const auto s = [](const char* follow, const char* lead) { return Dv::SettingsFrom(follow, lead); };
	Check(s(nullptr, nullptr).follow && Near(s(nullptr, nullptr).lead, 0.006) && s("", "").follow && s("1", nullptr).follow, "on by default");
	Check(!s("0", nullptr).follow && !s("0", "4").follow && !s(nullptr, "0").follow, "both ways back");
	Check(s(nullptr, "2").follow && Near(s(nullptr, "2").lead, 0.002) && !s(nullptr, "-3").follow, "the lead alone");
}

#if defined(__linux__)
// ---- A display controller, for the readings themselves: the C library's functions, for one card ----
namespace {
struct Card {
	static constexpr int kFd = 1000003; // no file of this process
	bool               on    = true;
	uint32_t           crtc  = 42; // the one that drives the display
	unsigned long long vblank = 0, ns = 1000000000ull;
	int                opens = 0, open_now = 0, masters = 0;
} g_card;
} // namespace
extern "C" {
int open(const char* path, int flags, ...) {
	if (std::strcmp(path, "/dev/dri/card0") == 0) {
		g_card.opens++, g_card.open_now++, g_card.masters++;
		return Card::kFd;
	}
	if (std::strncmp(path, "/dev/dri/", 9) == 0) return -1;
	mode_t mode = 0;
	if ((flags & O_CREAT) != 0) {
		va_list more;
		va_start(more, flags);
		mode = va_arg(more, mode_t);
		va_end(more);
	}
	return static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, flags, mode));
}
int __open_2(const char* path, int flags) { // (what open is in a build with _FORTIFY_SOURCE)
	return open(path, flags, 0);
}
int close(int fd) {
	if (fd != Card::kFd) return static_cast<int>(syscall(SYS_close, fd));
	g_card.open_now--;
	return 0;
}
int ioctl(int fd, unsigned long request, ...) noexcept {
	va_list more;
	va_start(more, request);
	void* const argument = va_arg(more, void*);
	va_end(more);
	if (fd != Card::kFd) return static_cast<int>(syscall(SYS_ioctl, fd, request, argument));
	if (request == DRM_IOCTL_DROP_MASTER) return g_card.masters--, 0;
	if (request == DRM_IOCTL_MODE_GETRESOURCES) {
		auto*          r     = static_cast<drm_mode_card_res*>(argument);
		const uint32_t ids[] = {41, 42, 43};
		std::copy(std::begin(ids), std::end(ids), reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(r->crtc_id_ptr)));
		r->count_crtcs = 3;
		return 0;
	}
	if (request == DRM_IOCTL_MODE_GETCRTC) { // 3840x2160 at 60 Hz
		auto* m       = static_cast<drm_mode_crtc*>(argument);
		m->mode_valid = 1;
		m->mode.clock = 594000, m->mode.htotal = 4400, m->mode.vtotal = 2250;
		return 0;
	}
	if (request != DRM_IOCTL_CRTC_GET_SEQUENCE) return -1;
	auto*      s      = static_cast<drm_crtc_get_sequence*>(argument);
	const bool active = g_card.on && s->crtc_id == g_card.crtc;
	s->active         = active;
	s->sequence       = active ? g_card.vblank : 0;
	s->sequence_ns    = active ? static_cast<long long>(g_card.ns) : 0;
	return 0;
}
}

// The display goes off for a while, and comes back on the same controller or on another: the timer follows it again within seconds. While it is off Kyty looks
// for it now and then, not at each vblank, and leaves nothing open and no card without its master.
void TestDisplayThatWasOff() {
	namespace Dv    = Libs::VideoOut::DisplayVblank;
	const auto read = [](int vblanks) { // how many of them can be read
		int n = 0;
		for (int i = 0; i < vblanks; i++) {
			g_card.vblank++;
			g_card.ns += 16666667;
			Dv::Reading r;
			if (!Dv::Read(&r)) continue;
			Check(std::fabs(r.period - 1.0 / 60) < 1e-6 && Near(r.vblank, static_cast<double>(g_card.ns) * 1e-9), "the reading is the display's");
			n++;
		}
		return n;
	};
	Check(read(20) >= 15 && g_card.opens == 1, "read from the first vblanks on");
	for (const uint32_t next: {42u, 43u}) {
		g_card.on = false;
		const int before = g_card.opens;
		Check(read(100) == 0 && g_card.opens == before && g_card.open_now == 1, "for a moment the controller is kept");
		Check(read(3000) == 0 && g_card.open_now == 0, "off");
		Check(g_card.opens - before >= 8 && g_card.opens - before <= 11, "looked for every five seconds");
		g_card.on   = true;
		g_card.crtc = next;
		Check(read(320) >= 1 && read(600) == 600 && g_card.open_now == 1, "followed again");
	}
	Check(g_card.masters == 0, "never the card's master");
}

// The controller as direct presentation reads it: the last vblank itself, not a rate.
void TestDisplayController() {
	namespace Dv    = Libs::VideoOut::DisplayVblank;
	const int  open = g_card.open_now;
	{
		Dv::Controller         c;
		Dv::Controller::Vblank v;
		Check(c.Shortest() == 0, "nothing is known before the first reading");
		g_card.vblank += 3, g_card.ns += 35000000;
		Check(c.Last(&v) && v.count == g_card.vblank && v.ns == static_cast<int64_t>(g_card.ns), "its last vblank");
		Check(c.Shortest() == 16666666 && c.Longest() > 4000000 && c.Longest() <= 50000000, "its refreshes");
		g_card.on = false;
		Check(!c.Last(&v) && g_card.open_now == open + 1, "off for a moment: nothing, and the controller is kept");
		for (int i = 0; i < 400; i++) (void)c.Last(&v);
		Check(g_card.open_now == open, "off for long: closed");
		g_card.on   = true;
		g_card.crtc = 41;
		int misses  = 0;
		while (!c.Last(&v) && misses < 1000) misses++;
		Check(misses < 320 && v.count == g_card.vblank && c.Shortest() == 16666666, "back on another controller");
	}
	Check(g_card.open_now == open && g_card.masters == 0, "leaves nothing open");
}
#endif

// The lowest rate of VRR in the display's own words.
void TestLowestVrrHz() {
	namespace Dv = Libs::VideoOut::DisplayVblank;
	std::vector<uint8_t> edid(256, 0);
	Check(Dv::LowestVrrHz(edid) == 0 && Dv::LowestVrrHz({}) == 0 && Dv::LowestVrrHz({edid.data(), 100}) == 0, "it does not say");
	const uint8_t range[] = {0, 0, 0, 0xfd, 0, 40, 75};
	std::copy(std::begin(range), std::end(range), edid.begin() + 72);
	Check(Dv::LowestVrrHz(edid) == 40, "a monitor's range");
	edid[76] = 3;
	Check(Dv::LowestVrrHz(edid) == 295, "one above 255 Hz");
	// A TV: a video block to pass over, then the HDMI Forum's and AMD's.
	const uint8_t cta[] = {2, 3, 27, 0, 0x42, 0x90, 0x04, 0x6b, 0xd8, 0x5d, 0xc4, 1, 0x78, 0x80, 1, 2, 48 | 0x40, 60, 0, 0x67, 0x1a, 0, 0, 1, 1, 44, 60};
	std::copy(std::begin(cta), std::end(cta), edid.begin() + 128);
	Check(Dv::LowestVrrHz(edid) == 48, "a TV: the higher of the two");
	edid[128 + 16] = 0;
	Check(Dv::LowestVrrHz(edid) == 44, "AMD's alone");
	edid[128 + 2] = 255; // broken: the blocks end nowhere
	edid[128 + 19] = 0x7f;
	(void)Dv::LowestVrrHz(edid);
	Check(Dv::LowestVrrHz({edid.data(), 200}) == 295, "half a block is none");
}

// Direct presentation on a 48-60 Hz TV behind amdgpu: refreshes follow the flips until six in a row come later than the longest one, and again after eleven
// that come close together (freesync.c, apply_fixed_refresh); in between they go in steps of the mode.
struct Tv {
	static constexpr double kShortest = 1000.0 / 60, kLongest = 1000.0 / 48;
	double vblank = 0, flip = -1000;
	bool   follows = false;
	int    count   = 0;
	double Flip(double at) { // when the picture appears; milliseconds
		const double apart = at - flip;
		flip               = at;
		const bool close = apart < 20.41, far = apart > 20.83;
		count = (follows ? far : close) ? count + 1 : (follows ? close : far) ? 0 : count;
		if (count > (follows ? 5 : 10)) {
			follows = !follows;
			count   = 0;
		}
		const double longest = follows ? kLongest : kShortest;
		while (at + 0.9 > vblank + longest) vblank += longest;
		return vblank = follows ? std::max(at + 0.9, vblank + kShortest) : vblank + kShortest;
	}
};

struct Shown {
	std::vector<double> stays;
	int                 repeats = 0;
	bool                follows = false;
};
// A title that takes `took(i)` ms for picture i and draws into two buffers. `others`: every so many pictures something else has the display refresh.
template <class Took>
Shown Play(Took took, bool repeats, double hold = 1000.0 / 30, int others = 0) {
	using Libs::Graphics::FlipPacer;
	const auto               ns = [](double ms) { return static_cast<int64_t>(ms * 1e6); };
	const auto               ms = [](int64_t t) { return static_cast<double>(t) / 1e6; };
	const FlipPacer::Display display {ns(Tv::kShortest), ns(Tv::kLongest)};
	FlipPacer                pacer(repeats);
	Tv                       tv;
	Shown                    out;
	FlipPacer::Plan          plan;
	double                   ready = 1000, at = 0, before = 0;
	for (int i = 0; i < 1200; i++) {
		// The buffer of the picture before the one on the screen is free since `at`; a title needs it 6 ms before it is done.
		const double free = ready + took(i);
		ready             = std::max(free, at + 6);
		pacer.Arrived(ns(ready), ready > free);
		if (i > 0) {
			const auto flip = [&](double t) {
				pacer.Flipped(ns(t));
				return tv.Flip(t);
			};
			if (plan.look != 0 && others != 0 && i % others == 0) {
				const double refresh = tv.Flip(at + 14.7); // (gamescope's, for the first moment there is)
				Check(ms(plan.look) > refresh - 0.25, "it can be seen when the pacer looks");
				plan = pacer.Again(plan, ns(refresh), display);
				Check(plan.repeat == 0 && plan.look == 0 && ms(plan.next) < refresh + Tv::kLongest - 0.9, "it takes the place of the repeat");
			} else if (plan.repeat != 0) {
				Check(plan.repeat > ns(at) && plan.repeat < plan.next && (plan.look == 0 || (plan.look > ns(at) && plan.look < plan.repeat)), "in order");
				(void)flip(ms(plan.repeat));
				out.repeats++;
			}
			for (int64_t last = plan.last; last != 0 && ms(last) < ready && last < plan.last + (2 * display.shortest); last += display.shortest) {
				(void)flip(ms(last));
			}
			at = flip(std::max(ready + 1.1, ms(plan.next)));
		} else {
			at = tv.Flip(ready);
		}
		if (i > 200) out.stays.push_back(at - before);
		before = at;
		plan   = pacer.Appeared(ns(at), ns(ready), ns(hold), display);
	}
	out.follows = tv.follows && (!repeats || pacer.Follows());
	return out;
}

double Share(const std::vector<double>& v, double low, double high) {
	return static_cast<double>(std::count_if(v.begin(), v.end(), [&](double x) { return x >= low && x <= high; })) / static_cast<double>(v.size());
}

void TestFlipPacer() {
	using Libs::Graphics::FlipPacer;
	constexpr int64_t        k60 = 16666667, k48 = 20833333;
	const FlipPacer::Display tv {k60, k48};
	Check(FlipPacer::Helps(tv, 2 * k60) && FlipPacer::Helps({16683350, k48}, 33333333), "30 pictures a second on a 48-60 Hz TV need repeats");
	Check(!FlipPacer::Helps(tv, k60) && !FlipPacer::Helps(tv, 3 * k60), "60 and 20 do not");
	Check(!FlipPacer::Helps({k60 / 2, k48}, 2 * k60) && !FlipPacer::Helps({k60, 0}, 2 * k60), "nor does a display of 120 Hz, or one without VRR");
	{
		FlipPacer pacer; // 60 a second: a flip a picture, the chip holds it until the refresh can end
		const auto p = pacer.Appeared(1000000000, 990000000, k60, tv);
		Check(p.repeat == 0 && p.look == 0 && p.last == 0 && p.next < 1000000000 + k60 && p.next > 1000000000 + k60 - 4000000, "one flip a picture");
		const auto q = pacer.Appeared(1000000000, 990000000, 2 * k60, {k60, 0});
		Check(q.repeat == 0 && q.next == 1000000000 + (2 * k60) - (k60 / 2), "without VRR: the refresh nearest to its time");
	}
	const auto steady = [](double ms) { return [ms](int) { return ms; }; };
	const auto uneven = [](int i) { return 34.0 + 4.0 * std::fabs(std::remainder(i * 0.377, 2.0)); }; // 34 to 38
	// As the title holds 30: every picture for two refreshes.
	const auto even = Play(steady(31), true);
	Check(even.follows && Share(even.stays, 33.3, 33.4) > 0.99, "30 a second: 33.3 ms each");
	// Slower than that, where the display goes in steps: 33 and 50 ms in turns. With repeats each picture stays as long as it took.
	const auto stepped = Play(steady(36), false);
	Check(!stepped.follows && stepped.repeats == 0 && Share(stepped.stays, 33, 34) + Share(stepped.stays, 49, 51) > 0.99 && Share(stepped.stays, 49, 51) > 0.1, "without repeats: steps");
	const auto followed = Play(steady(36), true);
	Check(followed.follows && Share(followed.stays, 35.5, 36.5) > 0.98, "with them: 36 ms each");
	const auto varied = Play(uneven, true);
	Check(varied.follows && Share(varied.stays, 33.3, 39) > 0.98, "and none a step late where the pictures differ");
	// Refreshes that something else asks for cost nothing.
	const auto disturbed = Play(steady(36), true, 1000.0 / 30, 3);
	Check(disturbed.follows && Share(disturbed.stays, 35, 37) > 0.98, "a refresh by itself in place of a repeat");
	// Between the ranges, and far below: as without repeats, not slower.
	for (const double slow: {45.0, 52.0, 70.0}) {
		const auto a = Play(steady(slow), true), b = Play(steady(slow), false);
		double     with = 0, without = 0;
		for (const double x: a.stays) with += x;
		for (const double x: b.stays) without += x;
		Check(with <= without * 1.005, "a slow title is not made slower");
	}
}

struct Lined {
	int    passed = 0; // over
	double most   = 0; // that one waited, ms
	double last   = 0; // ... the last one
};

// Pictures `apart` ms from each other for `seconds`, at a display that shows one 1/60 s at least and has `ahead` of them when the first comes. Each is on the
// screen `takes` ms after it came at the earliest, and where the display does not follow them, at its next refresh.
Lined PlayLine(double apart, double ahead, double seconds, bool follows = true, double takes = 1.2) {
	constexpr double kRefresh = 1000.0 / 60;
	struct Told {
		double at, waited;
	};
	Libs::Graphics::StandingLine line;
	std::vector<Told>            told; // the display says so once it shows them
	Lined                        shown;
	double                       place = ahead * kRefresh; // when it can show another one
	for (double now = 0; now < seconds * 1000; now += apart) {
		for (auto it = told.begin(); it != told.end() && it->at <= now; it = told.erase(it)) {
			line.Appeared(static_cast<int64_t>(it->waited * 1e6), static_cast<int64_t>(kRefresh * 1e6), follows);
		}
		if (line.TooLong()) {
			shown.passed++;
			continue;
		}
		double at = std::max(now + takes, place);
		at        = follows ? at : std::ceil(at / kRefresh - 1e-6) * kRefresh;
		place     = at + kRefresh;
		shown.last      = at - now;
		shown.most      = std::max(shown.most, shown.last);
		told.push_back({at, at - now});
	}
	return shown;
}

void TestStandingLine() {
	constexpr double k60 = 1000.0 / 60;
	for (const bool follows: {true, false}) {
		const int  usual = follows ? 0 : 1; // it waits for the next refresh where the display does not follow
		const auto two   = PlayLine(k60, 2, 1, follows);
		Check(two.passed == 2 - usual && two.last < usual * k60 + 2, "two pictures ahead of all others are gone after a second");
		Check(PlayLine(k60, 2, 600, follows).passed == 2 - usual, "and no others with them");
		Check(PlayLine(k60, 1, 1, follows).last < usual * k60 + 2 && PlayLine(k60, 1, 600, follows).passed == 1 - usual, "one ahead");
		Check(PlayLine(k60, 0, 600, follows).passed == 0 && PlayLine(18.4, 0, 600, follows).passed == 0, "without a line none is passed over");
		Check(PlayLine(18.4, 2, 600, follows).passed <= 1, "a line that goes by itself");
		const auto more = PlayLine(16.5, 0, 60, follows); // 60.6 a second
		Check(more.passed >= 34 && more.passed <= 45 && more.most < (1 + 0.3 * usual) * k60, "more pictures than refreshes: those that are too many");
		Check(PlayLine(k60, 0, 600, follows, 22).passed <= 12, "they wait for something else: rarer each time");
	}
}

int main() {
	TestTitleVblankHz();
	TestStamps();
	TestRefreshes();
	TestFlipDue();
	TestNextVblank();
	TestTitles();
	TestDisplayVblank();
	TestTitleSeesTheDisplaysRate();
	TestDisplayThatChanges();
#if defined(__linux__)
	TestDisplayThatWasOff();
	TestDisplayController();
#endif
	TestLowestVrrHz();
	TestFlipPacer();
	TestStandingLine();
	std::printf("VideoOutVrrTests: ok\n");
	return 0;
}
