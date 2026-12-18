#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_VRR_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_VRR_H_

#include <algorithm>
#include <cstdint>

namespace Libs::VideoOut {

// A flip every one, two, or three vblanks. An unset or malformed override keeps the title's rate.
[[nodiscard]] inline constexpr int ParseFlipRateOverride(const char* setting) {
	return setting != nullptr && setting[0] >= '0' && setting[0] <= '2' && setting[1] == '\0'
	           ? setting[0] - '0'
	           : -1;
}

} // namespace Libs::VideoOut

// Variable refresh. On a PS5 whose display runs VRR, a frame that a title flips with a vsync flip mode
// is shown as soon as it is ready instead of at the next tick of a fixed-rate vblank: the vblank comes
// with the frame, bounded only by the display's range. Without a frame to show, the output still
// refreshes (the display repeats the frame on screen). The title sees the same flip rate, flip
// status and events as at a fixed rate; only their times follow its frames.
namespace Libs::VideoOut::Vrr {

// All in seconds.
struct Timing {
	double period     = 0; // one vblank of the output mode (1 / vblank frequency)
	double min_frame  = 0; // the display's shortest frame (1 / its highest refresh); 0: not known
	double min_vblank = 0; // the shortest gap between two vblanks
	double max_hold   = 0; // the longest gap while a flip is pending (the display's lowest refresh)
};

// The PS5's VRR range is 48 to 120 Hz; two vblanks are at least a millisecond apart.
constexpr double MIN_REFRESH_HZ = 48.0;
constexpr double MIN_VBLANK_GAP = 0.001;

// The vblank rate a title gets. The configured rate (--vblank-frequency) says what the output can do. As on the console,
// a high rate (119 Hz or more) is only given to a title that asked for another output mode than the default one
// (sceVideoOutConfigureOutput with the 119.88 Hz mode); every other title gets 60 vblanks a second, also on a 120 Hz
// output. A title paced by vblanks that never asked for 120 Hz otherwise runs at twice its speed (Demon's Souls' intro
// video). Configured rates below 119 are given as they are. `always`: KYTY_VBLANK_HIGH_RATE=always with a rate set by
// hand (HighRateAlwaysApplies), the configured rate for every title, as before.
constexpr uint32_t HIGH_RATE_HZ    = 119;
constexpr uint32_t DEFAULT_RATE_HZ = 60;

// The output's rate. Not configured (no --vblank-frequency, or "auto"): the display's, as a console sees it: a display
// of 119 Hz or more (gamescope's refresh rate, DisplayHz) gives a 120 Hz output, any other display, or one whose rate is
// not known, a 60 Hz one. Configured: that rate.
constexpr uint32_t OutputHz(uint32_t configured_hz, bool automatic, uint32_t display_hz) {
	return !automatic ? configured_hz : (display_hz >= HIGH_RATE_HZ ? 120u : DEFAULT_RATE_HZ);
}

// Whether KYTY_VBLANK_HIGH_RATE=always applies: only to a rate set by hand. It keeps a title's pacing from before
// the output rate followed the display, when that rate was 60 unless set; with the display's rate (automatic) a title
// that never asked for 120 Hz would get 120 vblanks from a 120 Hz screen and flip twice as often (issue
// bc250-emulators #11: PPSA38500, a title default, at 60 fps with its movement sped up on a 120 Hz TV).
constexpr bool HighRateAlwaysApplies(bool always, bool automatic) {
	return always && !automatic;
}

constexpr uint32_t TitleVblankHz(uint32_t configured_hz, bool title_asked, bool always) {
	return configured_hz >= HIGH_RATE_HZ && !title_asked && !always ? DEFAULT_RATE_HZ : configured_hz;
}

inline Timing MakeTiming(uint32_t vblank_hz, uint32_t display_hz) {
	Timing t;
	t.period     = 1.0 / static_cast<double>(vblank_hz);
	t.min_frame  = display_hz != 0 ? 1.0 / static_cast<double>(display_hz) : 0.0;
	t.min_vblank = MIN_VBLANK_GAP;
	t.max_hold   = 1.0 / MIN_REFRESH_HZ;
	return t;
}

// When a port's next flip may be shown, the previous one having been shown at `last_flip`: the flip
// rate still holds (a flip every flip_rate + 1 vblank periods at most, so a title capped at 30 stays at
// 30), and the display shows no frame shorter than its highest refresh allows.
inline double FlipDue(double last_flip, int flip_rate, const Timing& t) {
	return last_flip + std::max(static_cast<double>(flip_rate + 1) * t.period, t.min_frame);
}

// When the vblank after one at `last_vblank` comes. With a flip ready to be shown at `flip_due` (a
// large value when none is): then, but not sooner than min_vblank after the last vblank. Otherwise one
// period after the last vblank, as at a fixed rate; while a flip is pending (the title asked for it and
// its frame is not done) the output waits for it up to the display's lowest refresh.
inline double NextVblank(double last_vblank, double flip_due, bool flip_pending, const Timing& t) {
	const double idle = last_vblank + (flip_pending ? std::max(t.period, t.max_hold) : t.period);
	return std::min(idle, std::max(flip_due, last_vblank + t.min_vblank));
}

// Only use a spare VRR tick for the pending real half of fixed 2x.
// Guest flips (including a retry) keep priority. Never add a vblank.
inline bool SpareRealSlot(bool for_flip, bool presented, double elapsed, const Timing& t) {
	return !for_flip && !presented && elapsed >= std::max(t.min_frame, t.period) - 1e-9;
}

// KYTY_VRR_ANCHOR (Etisare a0bf7127, adapted). The vblank thread times the next VRR vblank (NextVblank) and a port's
// next flip (FlipDue) from the previous ones. Counted from the time the thread woke, its wake-up lateness (Linux's
// timer slack, ~50 us) adds to every period, so 60 vblanks a second come at ~59.8 and a 30 fps flip rate at ~29.9.
// Parse: "1" counts from the due time (AnchorVblank), "0" only reports the lateness, anything else (unset or
// malformed) keeps the old timing and reports nothing.
[[nodiscard]] inline constexpr int ParseVrrAnchor(const char* setting) {
	return setting != nullptr && (setting[0] == '0' || setting[0] == '1') && setting[1] == '\0' ? setting[0] - '0'
	                                                                                             : -1;
}

// A vblank that came less than this after it was due counts from its due time; a later one (a frame that came late,
// a preempted thread) still counts from when it came, so a stall is never caught up with a burst of vblanks.
constexpr double VRR_ANCHOR_MAX_LATE = 0.0005;

// The time the vblank due at `scheduled` and woken for at `now` counts from.
[[nodiscard]] inline double AnchorVblank(double scheduled, double now, bool anchor) {
	const double late = now - scheduled;
	return anchor && late >= 0.0 && late < VRR_ANCHOR_MAX_LATE ? scheduled : now;
}

// The time a flip shown at a vblank counted from `at` (the thread woke at `now`) is recorded as shown, for the
// port's next FlipDue: `at`, but never before this flip was due (`due`, from the previous flip's time and the flip
// rate now), so anchoring never shortens a flip interval (a flip that became due after its vblank was scheduled, a
// flip rate changed at run time), and never after `now`. Without anchoring (`at` == `now`) it is `now`, as before.
[[nodiscard]] inline double FlipShownAt(double at, double now, double due) {
	return std::min(now, std::max(at, due));
}

// The lateness report of KYTY_VRR_ANCHOR=0/1: one line every `kWindow` VRR vblanks.
struct AnchorStats {
	static constexpr uint32_t kWindow = 600;
	uint32_t                  n = 0, over = 0, anchored = 0;
	double                    late_sum = 0, late_max = 0;
	// Counts one vblank; true when the window is full (report, then Reset).
	bool Note(double late, bool was_anchored) {
		n++;
		late_sum += std::max(late, 0.0);
		late_max = std::max(late_max, late);
		over += late >= VRR_ANCHOR_MAX_LATE ? 1u : 0u;
		anchored += was_anchored ? 1u : 0u;
		return n >= kWindow;
	}
	void Reset() { *this = AnchorStats {}; }
};

// Whether flips are timed for VRR now. KYTY_VRR=1 turns it on, KYTY_VRR=0 off; otherwise it is on while
// gamescope reports VRR in use on its display (GAMESCOPE_VRR_FEEDBACK on the root window, read once a
// second, and followed as it changes). gamescope's root window is the one of KYTYPS5_ROOT_DISPLAY when
// set, otherwise of $DISPLAY, or of :0 when $DISPLAY (the game Xwayland) has no gamescope state. A
// title that pegs the output to a fixed rate (sceVideoOutVrrPegToFixedRate) gets the fixed rate until
// it unpegs.
// Pure pacing decision: VRR is active only when enabled, not pegged by the title, and not paused
// for dynamic frame generation (FrameGenTick).
[[nodiscard]] inline constexpr bool ShouldPaceVrr(bool vrr_enabled, bool pegged, bool fg_paused) noexcept {
	return vrr_enabled && !pegged && !fg_paused;
}

[[nodiscard]] bool Active();
// The display's refresh rate as gamescope reports it (GAMESCOPE_DISPLAY_REFRESH_RATE_FEEDBACK), its
// highest under VRR; 0 when not known.
[[nodiscard]] uint32_t DisplayHz();
void                   SetPegged(bool pegged);
// Pauses VRR pacing while native FSR 3 frame generation needs fixed-rate vblank ticks.
void                   SetFrameGenPaused(bool paused);
// Starts reading gamescope's state, once (not with KYTY_VRR=0, or without X).
void Start();

} // namespace Libs::VideoOut::Vrr

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_VRR_H_
