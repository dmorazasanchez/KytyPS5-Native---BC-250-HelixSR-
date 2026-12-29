#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_DISPLAYVBLANK_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_DISPLAYVBLANK_H_

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

// The display's own vblanks. On a PS5 the vblank a title counts and flips at is the display's; here the
// output's fixed-rate vblank is a timer, and a frame it shows still has to reach the host's display,
// which takes it at its own vblank. A timer with its own phase hands frames over at any distance from
// that vblank: those that come too close to it are shown one refresh late, and the time a frame stays on
// screen then differs from the flip rate. So the timer keeps a fixed lead to the display's vblanks.
namespace Libs::VideoOut::DisplayVblank {

// All in seconds on the monotonic clock.
struct Reading {
	double vblank = 0; // the time of a vblank of the display
	double period = 0; // the display's refresh period, as measured between its vblanks
};

// The display's last vblank and its period; false when the host has no display to read them from, or
// the period is not measured yet.
[[nodiscard]] bool Read(Reading* out);

// The display controller itself, for one thread at a time: when its last vblank was, to the microsecond. Also where the vblanks follow the pictures (VRR):
// the last one is then the moment the picture on the screen began. Nanoseconds of the monotonic clock.
class Controller final {
public:
	struct Vblank {
		uint64_t count = 0;
		int64_t  ns    = 0;
	};
	Controller() = default;
	~Controller();
	Controller(const Controller&)            = delete;
	Controller& operator=(const Controller&) = delete;

	[[nodiscard]] bool    Last(Vblank* out);                    // false: none to read
	[[nodiscard]] int64_t Shortest() const { return m_period; } // a refresh of the display's mode; 0: not known (before the first Last)
	[[nodiscard]] int64_t Longest() const { return m_longest; } // the longest one that VRR allows; 0: not known

private:
	int      m_fd      = -1;
	uint32_t m_crtc    = 0;
	int      m_rests   = 0; // readings until the mode is read again
	int      m_lost    = 0; // readings in a row
	int64_t  m_period  = 0;
	int64_t  m_longest = 0;
};

// The lowest rate a display follows pictures at (VRR), from its EDID; 0: it does not say.
[[nodiscard]] uint32_t LowestVrrHz(std::span<const uint8_t> edid);

// Two switches, read once. KYTY_VBLANK_FOLLOW=0: the timer is free, 60.00 a second beside a display of 59.94; by default it follows the display's
// vblanks where the output has a fixed rate, as a console's does. KYTY_VBLANK_LEAD_MS=<ms>: how long before the display's vblank a tick comes, 6 by
// default: a picture that is handed over at the tick has to be drawn and taken by gamescope before that vblank, or it is on the screen a refresh later.
// (0 is a free timer too, as it was before there were two.)
constexpr double kLead = 0.006;
struct Settings {
	bool   follow = true;
	double lead   = kLead;
};
[[nodiscard]] Settings SettingsFrom(const char* follow, const char* lead_ms); // the two variables' values; null: not set
[[nodiscard]] Settings Chosen();

// The spacing of the ticks that keep the lead: the display's period, or a whole part of it where the
// output's vblank is faster than the display. 0 when the output's period is not a whole number of those
// (within a percent): such an output cannot follow this display.
inline double Grid(double period, double display_period) {
	if (period <= 0 || display_period <= 0) {
		return 0;
	}
	const double grid   = display_period / std::max(1.0, std::round(display_period / period));
	const double ratio  = period / grid;
	const double nearby = std::round(ratio);
	return nearby >= 1.0 && std::fabs(ratio - nearby) <= 0.01 * nearby ? grid : 0;
}

// What to add to the wait for the next tick, the last one having come at `tick`: it moves the ticks
// toward the grid `lead` before the display's vblanks, half of the distance at a time and no more than
// `max_step`, so the vblanks a title sees never jump.
inline double Correction(double tick, double period, const Reading& display, double lead, double max_step) {
	const double grid = Grid(period, display.period);
	if (grid <= 0) {
		return 0;
	}
	const double phase = std::remainder(tick - (display.vblank - lead), grid); // in [-grid / 2, grid / 2]
	return std::clamp(-0.5 * phase, -max_step, max_step);
}

// No vblank of the title's is longer or shorter by more than this for the display's sake, whatever happens to that: a lost or new display, another mode.
constexpr double kMostStep = 0.0005;

// What to add to the wait for the next tick. Nothing where the display's vblanks say nothing: none to read (null), VRR in use on it (`varies`), or a
// period that is not the one the display is said to have (`display_hz`, 0: not known).
inline double Step(double tick, double period, const Reading* display, bool varies, uint32_t display_hz, double lead) {
	if (display == nullptr || varies || (display_hz != 0 && std::fabs(display->period * display_hz - 1.0) > 0.01)) {
		return 0;
	}
	return Correction(tick, period, *display, lead, kMostStep);
}

// How long before a vblank of the display a tick at `tick` comes, 0 where the ticks do not follow its refreshes: another rate, or one that varies.
inline double Before(double tick, double period, const Reading& display) {
	if (Grid(period, display.period) != display.period) {
		return 0;
	}
	const double before = std::fmod(display.vblank - tick, display.period);
	return before > 0 ? before : before + display.period;
}

// A tick of the title's vblanks beside a display that they do not follow, for the pictures that go out at the display's own refreshes: how many of those a
// vblank lasts, and how long the tick comes before the next. Nothing where the title's vblanks follow the display (Grid), where that is slower, or where what
// is read is not the rate the display is said to have (`display_hz`).
struct Beside {
	double refreshes = 0, lead = 0;
};
inline Beside BesideOf(double tick, double period, const Reading& display, double display_hz) {
	if (display.period <= 0 || display.period > 0.99 * period || Grid(period, display.period) > 0 || std::fabs(display.period * display_hz - 1.0) > 0.01) {
		return {};
	}
	const double before = std::fmod(display.vblank - tick, display.period);
	return {period / display.period, before > 0 ? before : before + display.period};
}

} // namespace Libs::VideoOut::DisplayVblank

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_DISPLAYVBLANK_H_
