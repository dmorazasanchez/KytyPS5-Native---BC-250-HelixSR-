#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_FLIPPACER_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_FLIPPACER_H_

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace Libs::Graphics {

// When a flip goes to the display chip, for pictures that stay on the screen for a time (a flip rate of 30 a second).
//
// A display whose refreshes follow the pictures (VRR) has a longest refresh too, 1/48 s on many TVs. A title at 30
// pictures a second is past it with every one: the display then refreshes by itself, and amdgpu stops following after the
// sixth flip in a row that comes so late (freesync.c, apply_fixed_refresh). From then on the display goes in steps of its
// mode, 1/60 s, and a title that needs 36 ms a picture gets 33 and 50 ms in turns.
// Shown a second time halfway, a picture leaves no refresh longer than that, and the display goes on following: the next
// one can appear at any time from two of the shortest to two of the longest refreshes after it (33.3 to 41.7 ms). It
// costs nothing here, the display reads the title's own buffer once more.
//
// So this plans, each time a picture has appeared, when it is shown again and when the next one may come. Within that
// range a picture stays as long as the title takes for one, and not a little longer or shorter each time as one is late or
// early: pictures wait for their time, kMargin on average, so that one that took longer is still there for its own. What
// the title draws is never slowed to fit: with more than that waiting, the pictures go faster.
//
// Others make the display refresh too: gamescope shows everything again when something is drawn into any other window, be
// it hidden behind the title's (a terminal, for one). A repeat after such a refresh would be one too many and push the next
// picture back by a whole refresh, so it is only sent once it is clear that there was none (`look`, Again).
//
// Times are nanoseconds of the monotonic clock. A flip's time is when the chip gets it; the picture appears kPorch later,
// or when the refresh going on can end. Measured on a 48-60 Hz TV, and tried on recorded frame times of GTA VI (its
// heaviest drive: pictures more than 5 ms off the title's own step 36% -> 14%, the change from one to the next 6.4 -> 2.8 ms).
class FlipPacer final {
public:
	struct Display {
		int64_t shortest = 0; // of its refreshes: the mode's
		int64_t longest  = 0; // of those that follow the pictures; 0: they do not
	};
	struct Plan {
		int64_t next   = 0; // the next picture's flip: not before this
		int64_t repeat = 0; // the same picture again; 0: not
		int64_t look   = 0; // the repeat is sent at this time, unless the display has refreshed by itself (Again); 0: at once
		int64_t last   = 0; // and once more if the next picture is not there by then; 0: not
	};

	static constexpr int64_t kPorch  = 900'000;   // from a flip to its picture, when the display waits for it
	static constexpr int64_t kLead   = 1'100'000; // from the title's picture to its flip, when nothing holds it
	static constexpr int64_t kEarly  = 2'000'000; // a flip for the first moment a refresh can end comes this much sooner: the chip holds it
	static constexpr int64_t kMargin = 4'000'000;
	static constexpr int64_t kGuard  = 1'500'000; // kept from the end of the longest refresh, for flips that are late

	// `repeats`: whether a picture may be shown again at all.
	explicit FlipPacer(bool repeats = true): m_repeats(repeats) {}

	// Whether pictures that stay for `hold` need a second showing for the display to follow them: they stay longer than its
	// longest refresh, and that is less than two of the shortest (else the driver shows them again itself). Only for those
	// that stay for two refreshes: 30 a second on a display of 60 Hz.
	[[nodiscard]] static bool Helps(const Display& d, int64_t hold) {
		return d.shortest > 0 && d.longest > d.shortest + (2 * kGuard) && d.longest < 2 * d.shortest && hold > d.longest &&
		       std::abs(hold - (2 * d.shortest)) < d.shortest / 4;
	}

	// The title's next picture was there at `ready`. `waited`: its drawing was held up by the display (the buffer it goes
	// into was still shown), so what it took says nothing about the title's own pace.
	void Arrived(int64_t ready, bool waited) {
		if (m_ready != 0 && m_hold != 0) {
			const int64_t took = std::clamp(ready - m_ready, m_hold, m_hold * 3 / 2);
			m_pace += ((waited ? std::min(took, m_pace) : took) - m_pace) / 8;
		}
		m_ready = ready;
	}

	// The picture that was there at `ready` is on the screen since `at` (`exact`: as the display says, not a guess); it
	// stays for at least `hold`.
	[[nodiscard]] Plan Appeared(int64_t at, int64_t ready, int64_t hold, const Display& d, bool exact = true) {
		const int64_t shown = exact && m_exact ? at - m_at : 0;
		m_at                = at;
		m_exact             = exact;
		const bool helps    = m_repeats && Helps(d, hold);
		if (hold != m_hold || !helps) {
			m_hold    = hold;
			m_pace    = hold;
			m_follows = false;
			m_apart   = false;
			m_count   = 0;
			m_tries   = 0;
			m_stay    = 0;
		}
		if (!helps) {
			return Single(at, hold, d);
		}
		Look(shown, d.shortest);
		const int64_t step = d.shortest;
		const int64_t most = 2 * (d.longest - kGuard);
		// Past that there is a gap to the next range, and nothing to gain: the display goes in steps, as it does by itself.
		m_apart = m_pace > most + (m_apart ? 3'500'000 : 5'000'000);
		m_stay  = 0;
		if (m_apart) {
			return Single(at, hold, d);
		}
		if (!m_follows) {
			return Wake(at, step);
		}
		const int64_t waited = at - ready - kPorch - kLead;
		m_stay               = std::clamp(m_pace + ((kMargin - waited) * 3 / 10), hold, most);
		const int64_t repeat = std::min(m_stay - step, d.longest - kGuard);
		Plan          p;
		p.repeat = Flip(at + repeat, at, step);
		p.next   = Flip(at + m_stay, at + repeat, step);
		// (One for the first moment there is falls together with a refresh that others asked for.)
		p.look = repeat > step + kLook ? std::max(at + step - kSeen, p.repeat - kSend) : 0;
		return p;
	}

	// The flip for a picture that comes after one shown since `at`, which is to stay for `hold` and is not shown again.
	[[nodiscard]] static int64_t After(int64_t at, int64_t hold, const Display& d) { return Single(at, hold, d).next; }

	// The display has refreshed at `at` without being asked, before the repeat of plan `p` was sent: that takes its place.
	[[nodiscard]] Plan Again(Plan p, int64_t at, const Display& d) {
		Flipped(at - kPorch);
		p.repeat = 0;
		p.look   = 0;
		p.next   = Flip(std::clamp(m_at + m_stay, at + d.shortest, at + d.longest - kGuard), at, d.shortest);
		return p;
	}

	// The chip gets a flip at `flip`, a picture's or a repeat's. The driver counts how far they are apart.
	void Flipped(int64_t flip) {
		const int64_t apart = flip - m_flip;
		m_flip              = flip;
		const bool close = apart < 20'000'000, far = apart > 20'833'000; // (its own limit for close is 20.4 ms)
		if (m_follows ? far : close) {
			m_count++;
		} else if (m_follows ? close : far) {
			m_count = 0;
		}
		if (m_count > (m_follows ? 4 : 11)) {
			Set(!m_follows);
		}
	}

	[[nodiscard]] bool    Follows() const { return m_follows; } // as far as it can be told from here
	[[nodiscard]] int64_t Pace() const { return m_pace; }

private:
	static constexpr int64_t kLate = 1'400'000; // before the end of a refresh: the last moment for a flip to be in it
	static constexpr int64_t kSeen = 100'000;   // the display's vblank counter tells of a refresh before it begins (0.25 ms)
	static constexpr int64_t kSend = 1'600'000; // from sending a flip to its time
	static constexpr int64_t kLook = 1'200'000; // a repeat has to come this long after the first moment there is, to be sent after a look

	// The flip for a picture that is to appear at `at`, the refresh before it having begun at `from`.
	static int64_t Flip(int64_t at, int64_t from, int64_t step) { return at - kPorch - (at - from < step + 200'000 ? kEarly : 0); }

	// One flip a picture: the display follows without help, or goes in steps and takes the nearest one.
	static Plan Single(int64_t at, int64_t hold, const Display& d) {
		const bool follows = d.longest != 0 && (hold <= d.longest || d.longest >= 2 * d.shortest);
		Plan       p;
		p.next = follows ? Flip(at + hold, at, d.shortest) : at + hold - (d.shortest / 2);
		return p;
	}

	// The display goes in steps. Eleven flips in a row less than 20.4 ms apart make it follow again: a repeat in the
	// refresh that no picture could end, the picture in the middle of its own. Titles that need longer than their flip rate
	// miss that too often; for them there is a second repeat just before the picture's refresh begins. It can cost a picture
	// a step, so it is only tried after a while, and not for ever.
	Plan Wake(int64_t at, int64_t step) {
		constexpr int kPlain = 8, kHard = 24, kRest = 300;
		m_tries = m_tries < kHard + kRest ? m_tries + 1 : 0;
		Plan p;
		p.next = at + step + (step / 2);
		if (m_tries <= kHard) {
			p.repeat = std::clamp(m_flip + 19'500'000, at + kLead, at + step - kLate);
			p.last   = m_tries > kPlain ? at + (2 * step) - kLate : 0;
		}
		return p;
	}

	// How long the last picture was shown tells how the display goes: one that was to stay for a time between two of its
	// steps and came to one of them, or the other way round.
	void Look(int64_t shown, int64_t step) {
		const auto off = [step](int64_t t) { return std::abs(((t + (step / 2)) % step) - (step / 2)); };
		if (shown <= 0 || shown > 8 * step) {
			return;
		}
		if (!m_follows) {
			if (off(shown) > 700'000) {
				Set(true);
			}
			return;
		}
		m_stepped = m_stay != 0 && off(m_stay) > 1'500'000 && off(shown) < 30'000 && shown > m_stay - 200'000 ? m_stepped + 1 : 0;
		if (m_stepped > 2) {
			Set(false);
		}
	}

	void Set(bool follows) {
		m_follows = follows;
		m_count   = 0;
		m_stepped = 0;
		m_tries   = 0;
	}

	bool    m_repeats = true;
	bool    m_exact   = false; // m_at
	int64_t m_hold    = 0;
	int64_t m_pace    = 0; // what the title takes for a picture
	int64_t m_ready   = 0; // when its last one was there
	int64_t m_at      = 0; // when the picture on the screen appeared
	int64_t m_flip    = 0;
	int64_t m_stay    = 0; // how long it is to stay; 0: not planned
	int     m_count   = 0; // flips in a row that speak for the other way
	int     m_stepped = 0;
	int     m_tries   = 0;     // pictures shown while the display was to be woken
	bool    m_follows = false; // the display follows the pictures now, else it goes in steps
	bool    m_apart   = false; // the title's pace is between two ranges
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_WINDOW_FLIPPACER_H_
